/*
 * server.c - the web server for Vardhan on Render.
 *
 * It does three things, in plain C with POSIX sockets:
 *   1. serves the landing page (site/) and the browser app (site/app/),
 *      gzipped when the browser accepts it;
 *   2. relays the app's requests for prices, news and AI (/api/fetch?u=...),
 *      because browsers may not call Yahoo or Google News directly (CORS),
 *      and so the Gemini key stays on the server and never reaches a browser;
 *   3. caches those replies on disk, and limits AI calls per visitor, so many
 *      visitors share one free AI quota fairly.
 *
 * One process per connection (fork). Upstream requests use the curl program,
 * started with execvp and an argument list, so nothing passes through a shell.
 *
 * Environment: PORT (Render sets it), GEMINI_API_KEY, GEMINI_MODEL (optional),
 *              AI_PER_HOUR (default 60).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <strings.h>
#include <sys/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_REQ   (512 * 1024)
#define CACHE_DIR "/tmp/vardhan-cache"
#define RATE_DIR  "/tmp/vardhan-rate"

static const char *ROOT = "site";

/* Hosts the app may reach through the relay. Anything else is refused. */
static const char *ALLOWED[] = {
    "query1.finance.yahoo.com", "query2.finance.yahoo.com", "news.google.com",
    "generativelanguage.googleapis.com", "api.openai.com", "api.groq.com", "openrouter.ai", NULL
};

typedef struct {
    char method[8], path[2048], query[4096], ip[64];
    char ctype[128], auth[400], gkey[200];
    bool gzip_ok;
    char *body; long blen;
} Req;

/* ------------------------------- helpers ------------------------------- */
static void send_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    while (n) { ssize_t w = write(fd, p, n); if (w <= 0) { if (errno == EINTR) continue; return; } p += w; n -= (size_t)w; }
}
static void sendf(int fd, const char *fmt, ...) {
    char b[4096]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n > 0) send_all(fd, b, (size_t)(n < (int)sizeof b ? n : (int)sizeof b - 1));
}
static void reply(int fd, int code, const char *type, const char *extra, const void *body, size_t n) {
    const char *msg = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 403 ? "Forbidden" : code == 429 ? "Too Many Requests" : code == 405 ? "Method Not Allowed" : code == 301 ? "Moved Permanently" : "Bad Request";
    sendf(fd, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\nX-Content-Type-Options: nosniff\r\n%s\r\n", code, msg, type, n, extra ? extra : "");
    if (n && body) send_all(fd, body, n);              /* body NULL: headers only (HEAD) */
}
static void reply_text(int fd, int code, const char *s) { reply(fd, code, "application/json", NULL, s, strlen(s)); }

static unsigned long long fnv(const void *p, size_t n, unsigned long long h) {
    const unsigned char *c = p; while (n--) { h ^= *c++; h *= 1099511628211ULL; } return h;
}
static int hexv(int c) { return isdigit(c) ? c - '0' : (tolower(c) - 'a' + 10); }
static void url_decode(const char *in, char *out, size_t n) {
    size_t k = 0;
    for (; *in && k + 1 < n; in++) {
        if (*in == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) { out[k++] = (char)(hexv(in[1]) * 16 + hexv(in[2])); in += 2; }
        else out[k++] = *in == '+' ? ' ' : *in;
    }
    out[k] = 0;
}
static char *read_file(const char *path, long *len) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1); if (!b) { fclose(f); return NULL; }
    long r = (long)fread(b, 1, (size_t)n, f); fclose(f); b[r] = 0; *len = r; return b;
}

/* ------------------------------ static files ----------------------------- */
static const char *mime(const char *p) {
    const char *e = strrchr(p, '.'); if (!e) return "application/octet-stream";
    if (!strcmp(e, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(e, ".js")) return "text/javascript; charset=utf-8";
    if (!strcmp(e, ".wasm")) return "application/wasm";
    if (!strcmp(e, ".css")) return "text/css; charset=utf-8";
    if (!strcmp(e, ".png")) return "image/png";
    if (!strcmp(e, ".jpg")) return "image/jpeg";
    if (!strcmp(e, ".svg")) return "image/svg+xml";
    if (!strcmp(e, ".ico")) return "image/x-icon";
    if (!strcmp(e, ".zip")) return "application/zip";
    if (!strcmp(e, ".gz")) return "application/gzip";
    if (!strcmp(e, ".pdf")) return "application/pdf";
    return "application/octet-stream";
}
static void serve_file(int fd, Req *r) {
    char rel[2100]; snprintf(rel, sizeof rel, "%s", r->path);
    if (strstr(rel, "..") || strchr(rel, '\\')) { reply_text(fd, 403, "{}"); return; }
    if (!strcmp(rel, "/app")) { reply(fd, 301, "text/plain", "Location: /app/\r\n", "", 0); return; }
    size_t L = strlen(rel); if (rel[L - 1] == '/') snprintf(rel + L, sizeof rel - L, "index.html");
    char path[2400]; snprintf(path, sizeof path, "%s%s", ROOT, rel);
    struct stat st; if (stat(path, &st) || !S_ISREG(st.st_mode)) { const char *m = "<h1>Not found</h1>"; reply(fd, 404, "text/html", NULL, m, strlen(m)); return; }
    /* The app uses threads (SharedArrayBuffer), which browsers allow only on an isolated page. */
    bool app = !strncmp(rel, "/app/", 5);
    char extra[600]; int k = 0;
    if (app) k += snprintf(extra + k, sizeof extra - (size_t)k, "Cross-Origin-Opener-Policy: same-origin\r\nCross-Origin-Embedder-Policy: require-corp\r\nCross-Origin-Resource-Policy: same-origin\r\n");
    bool long_cache = strstr(rel, "/img/") != NULL;
    k += snprintf(extra + k, sizeof extra - (size_t)k, "Cache-Control: %s\r\n", long_cache ? "public, max-age=86400" : "no-cache");
    char gz[2410]; snprintf(gz, sizeof gz, "%s.gz", path); struct stat gs;
    const char *send_path = path;
    if (r->gzip_ok && !stat(gz, &gs)) { send_path = gz; k += snprintf(extra + k, sizeof extra - (size_t)k, "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n"); }
    long n = 0; char *b = read_file(send_path, &n);
    if (!b) { reply_text(fd, 404, "{}"); return; }
    reply(fd, 200, mime(path), extra, !strcmp(r->method, "HEAD") ? NULL : b, (size_t)n);
    free(b);
}

/* --------------------------------- relay --------------------------------- */
static bool host_allowed(const char *url, char *host, size_t hn) {
    if (strncmp(url, "https://", 8)) return false;
    const char *h = url + 8; size_t L = strcspn(h, "/:?#");
    if (L == 0 || L >= hn) return false;
    memcpy(host, h, L); host[L] = 0;
    for (int i = 0; ALLOWED[i]; i++) if (!strcasecmp(host, ALLOWED[i])) return true;
    return false;
}

/* Runs curl with an argument list; the reply body goes to `out`. Returns the HTTP status. */
static int curl_run(char *const argv[]) {
    int pfd[2]; if (pipe(pfd)) return 0;
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        dup2(pfd[1], 1); close(pfd[0]); close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY); if (dn >= 0) dup2(dn, 2);
        execvp("curl", argv); _exit(127);
    }
    close(pfd[1]);
    char code[16] = { 0 }; ssize_t n = read(pfd[0], code, sizeof code - 1); (void)n; close(pfd[0]);
    int st; waitpid(pid, &st, 0);
    return atoi(code);
}

/* At most AI_PER_HOUR fresh AI answers per visitor per hour (cached answers are free). */
static bool rate_ok(const char *ip) {
    int lim = getenv("AI_PER_HOUR") ? atoi(getenv("AI_PER_HOUR")) : 60;
    mkdir(RATE_DIR, 0700);
    char p[300]; snprintf(p, sizeof p, RATE_DIR "/%llx-%ld", fnv(ip, strlen(ip), 1469598103934665603ULL), (long)(time(NULL) / 3600));
    int c = 0; FILE *f = fopen(p, "r"); if (f) { if (fscanf(f, "%d", &c) != 1) c = 0; fclose(f); }
    if (c >= lim) return false;
    f = fopen(p, "w"); if (f) { fprintf(f, "%d", c + 1); fclose(f); }
    return true;
}

static void relay(int fd, Req *r) {
    char url[4200] = "", host[256];
    for (char *q = r->query; q && *q; ) {               /* find u=... in the query string */
        char *amp = strchr(q, '&'); if (amp) *amp = 0;
        if (!strncmp(q, "u=", 2)) url_decode(q + 2, url, sizeof url);
        q = amp ? amp + 1 : NULL;
    }
    if (!host_allowed(url, host, sizeof host)) { reply_text(fd, 403, "{\"error\":{\"message\":\"This address is not allowed\"}}"); return; }
    bool post = !strcmp(r->method, "POST"), gemini = !strcasecmp(host, "generativelanguage.googleapis.com");
    bool ai = post;

    char key[220] = "";                                  /* the server's Gemini key, unless the visitor sent their own */
    if (gemini) {
        if (r->gkey[0]) snprintf(key, sizeof key, "%s", r->gkey);
        else if (getenv("GEMINI_API_KEY") && *getenv("GEMINI_API_KEY")) snprintf(key, sizeof key, "%s", getenv("GEMINI_API_KEY"));
        else { reply_text(fd, 200, "{\"error\":{\"message\":\"The built-in AI is not set up on this server yet (GEMINI_API_KEY)\"}}"); return; }
        const char *gm = getenv("GEMINI_MODEL");          /* the server can pin the model, e.g. when Google renames one */
        char *m = strstr(url, "/models/"), *c = m ? strchr(m, ':') : NULL;
        if (gm && *gm && m && c) { char tail[400]; snprintf(tail, sizeof tail, "%s", c); snprintf(m + 8, sizeof url - (size_t)(m + 8 - url), "%s%s", gm, tail); }
    }

    /* cache: prices and news for 30 minutes; identical AI questions (same headlines) for 6 hours */
    mkdir(CACHE_DIR, 0700);
    unsigned long long h = fnv(url, strlen(url), 1469598103934665603ULL);
    if (post && r->body) h = fnv(r->body, (size_t)r->blen, h);
    if (post && r->auth[0]) h = fnv(r->auth, strlen(r->auth), h);   /* never share answers bought with someone's own key */
    char cpath[300]; snprintf(cpath, sizeof cpath, CACHE_DIR "/%016llx", h);
    int ttl = ai ? 6 * 3600 : 1800;
    struct stat st;
    if (!stat(cpath, &st) && time(NULL) - st.st_mtime < ttl && st.st_size > 0) {
        long n; char *b = read_file(cpath, &n);
        if (b) { reply(fd, 200, "application/octet-stream", "Cache-Control: no-store\r\nX-Cache: hit\r\n", b, (size_t)n); free(b); return; }
    }
    if (ai && !r->gkey[0] && !r->auth[0] && !rate_ok(r->ip)) {
        reply_text(fd, 200, "{\"error\":{\"message\":\"You have asked the AI a lot this hour. Please try again in a little while.\"}}"); return;
    }

    char tmp[320], bodyf[320], hdr_key[260], hdr_auth[460], hdr_ct[160];
    snprintf(tmp, sizeof tmp, CACHE_DIR "/tmp-%d", (int)getpid());
    snprintf(bodyf, sizeof bodyf, CACHE_DIR "/body-%d", (int)getpid());
    char *argv[40]; int k = 0;
    argv[k++] = "curl"; argv[k++] = "-s"; argv[k++] = "-L"; argv[k++] = "--max-time"; argv[k++] = ai ? "90" : "25";
    argv[k++] = "-A"; argv[k++] = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0 Safari/537.36";
    argv[k++] = "-o"; argv[k++] = tmp; argv[k++] = "-w"; argv[k++] = "%{http_code}";
    if (post) {
        FILE *f = fopen(bodyf, "wb"); if (f) { if (r->body) fwrite(r->body, 1, (size_t)r->blen, f); fclose(f); }
        snprintf(hdr_ct, sizeof hdr_ct, "Content-Type: %s", r->ctype[0] ? r->ctype : "application/json");
        argv[k++] = "-X"; argv[k++] = "POST"; argv[k++] = "-H"; argv[k++] = hdr_ct;
        argv[k++] = "--data-binary"; static char at[340]; snprintf(at, sizeof at, "@%s", bodyf); argv[k++] = at;
        if (key[0]) { snprintf(hdr_key, sizeof hdr_key, "x-goog-api-key: %s", key); argv[k++] = "-H"; argv[k++] = hdr_key; }
        if (r->auth[0]) { snprintf(hdr_auth, sizeof hdr_auth, "Authorization: %s", r->auth); argv[k++] = "-H"; argv[k++] = hdr_auth; }
    }
    argv[k++] = "--"; argv[k++] = url; argv[k] = NULL;
    int code = curl_run(argv);
    unlink(bodyf);
    long n = 0; char *b = read_file(tmp, &n);
    if (code == 200 && b && n > 0) rename(tmp, cpath); else unlink(tmp);
    if (!b) { reply_text(fd, 200, "{\"error\":{\"message\":\"The server could not reach that service\"}}"); return; }
    reply(fd, 200, "application/octet-stream", "Cache-Control: no-store\r\n", b, (size_t)n);
    free(b);
}

/* -------------------------------- requests ------------------------------- */
static void handle(int fd, const char *peer) {
    struct timeval tv = { 30, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char *buf = malloc(MAX_REQ + 1); long got = 0; char *hend = NULL;
    while (got < MAX_REQ && !(hend = strstr(buf, "\r\n\r\n"))) {
        ssize_t n = read(fd, buf + got, (size_t)(MAX_REQ - got)); if (n <= 0) { free(buf); return; }
        got += n; buf[got] = 0;
    }
    if (!hend) { free(buf); return; }
    Req r; memset(&r, 0, sizeof r); snprintf(r.ip, sizeof r.ip, "%s", peer);
    char target[6200] = "";
    if (sscanf(buf, "%7s %6199s", r.method, target) != 2) { free(buf); return; }
    char *q = strchr(target, '?'); if (q) { *q = 0; snprintf(r.query, sizeof r.query, "%s", q + 1); }
    url_decode(target, r.path, sizeof r.path);
    long clen = 0;
    for (char *ln = strstr(buf, "\r\n") + 2; ln < hend; ) {
        char *e = strstr(ln, "\r\n"); *e = 0;
        char *c = strchr(ln, ':');
        if (c) { *c = 0; char *v = c + 1; while (*v == ' ') v++;
            if (!strcasecmp(ln, "Content-Length")) clen = atol(v);
            else if (!strcasecmp(ln, "Accept-Encoding")) r.gzip_ok = strstr(v, "gzip") != NULL;
            else if (!strcasecmp(ln, "Content-Type")) snprintf(r.ctype, sizeof r.ctype, "%s", v);
            else if (!strcasecmp(ln, "Authorization")) snprintf(r.auth, sizeof r.auth, "%s", v);
            else if (!strcasecmp(ln, "x-goog-api-key")) snprintf(r.gkey, sizeof r.gkey, "%s", v);
            else if (!strcasecmp(ln, "X-Forwarded-For")) { size_t L = strcspn(v, ","); if (L < sizeof r.ip) { memcpy(r.ip, v, L); r.ip[L] = 0; } }
        }
        ln = e + 2;
    }
    long have = got - (hend + 4 - buf);
    if (clen < 0 || clen > MAX_REQ - (hend + 4 - buf)) { reply_text(fd, 400, "{}"); free(buf); return; }
    while (have < clen) { ssize_t n = read(fd, hend + 4 + have, (size_t)(clen - have)); if (n <= 0) break; have += n; }
    r.body = hend + 4; r.blen = have < clen ? have : clen;

    if (!strcmp(r.path, "/healthz")) reply_text(fd, 200, "{\"ok\":true}");
    else if (!strcmp(r.path, "/api/fetch")) relay(fd, &r);
    else if (!strcmp(r.method, "GET") || !strcmp(r.method, "HEAD")) serve_file(fd, &r);
    else reply_text(fd, 405, "{}");
    free(buf);
}

int main(int argc, char **argv) {
    if (argc > 1) ROOT = argv[1];
    int port = getenv("PORT") ? atoi(getenv("PORT")) : 8080;
    signal(SIGCHLD, SIG_IGN); signal(SIGPIPE, SIG_IGN);
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)port), .sin_addr.s_addr = INADDR_ANY };
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 64)) { perror("bind"); return 1; }
    printf("Vardhan server on :%d, serving %s, AI key %s\n", port, ROOT, getenv("GEMINI_API_KEY") ? "set" : "NOT set");
    fflush(stdout);
    for (;;) {
        struct sockaddr_in pa; socklen_t pl = sizeof pa;
        int c = accept(s, (struct sockaddr *)&pa, &pl); if (c < 0) continue;
        pid_t pid = fork();
        if (pid == 0) {
            close(s);
            signal(SIGCHLD, SIG_DFL);                 /* so waitpid() on curl works in the child */
            char ip[64]; inet_ntop(AF_INET, &pa.sin_addr, ip, sizeof ip);
            handle(c, ip); shutdown(c, SHUT_WR); close(c); _exit(0);
        }
        close(c);
    }
}
