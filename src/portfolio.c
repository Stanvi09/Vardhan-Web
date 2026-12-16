/*
 * portfolio.c - what you actually invested, and what it's worth now.
 *
 * Every investment is a transaction kept in a LINKED LIST (newest first) and
 * saved to the user's own file. To value one, we find the price on the day you
 * bought with BINARY SEARCH over the sorted trading dates, then compare it with
 * today's price. Sales are transactions too: you can only sell what you held
 * that day, and sold units leave at their average cost, so the profit you
 * booked (realised) is kept apart from what you still own. XIRR (your yearly
 * return, taking timing into account) is solved with Newton's method.
 */
#include "model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define SAFE_RATE 0.07

/* days between two YYYYMMDD dates (simple civil-date arithmetic) */
static long days_from_civil(int ymd) {
    int y = ymd / 10000, m = ymd / 100 % 100, d = ymd % 100;
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}
long port_days(int a, int b) { return days_from_civil(b) - days_from_civil(a); }

/* BINARY SEARCH: last trading day on or before `date` (-1 if none) */
int price_index(const Stock *s, int date) {
    int lo = 0, hi = s->n - 1, ans = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (s->date[mid] <= date) { ans = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return ans;
}

int port_today(const Universe *u) { const Stock *s = &u->s[u->idx_in]; return s->n ? s->date[s->n - 1] : 20261120; }

/* date `months` before today */
int port_months_ago(const Universe *u, int months) {
    int t = port_today(u), y = t / 10000, m = t / 100 % 100, d = t % 100;
    m -= months; while (m <= 0) { m += 12; y--; }
    if (d > 28) d = 28;
    return y * 10000 + m * 100 + d;
}

void port_free(Portfolio *p) { Txn *t = p->head; while (t) { Txn *n = t->next; free(t); t = n; } p->head = NULL; p->n = 0; }

/* Price of anything you can hold on a date. A deposit is priced as an index that
 * grows 7% a year, so buying and selling deposits works exactly like shares. */
#define DEP_BASE 20000101
double port_price(const Universe *u, const char *sym, int date) {
    if (!strcmp(sym, "DEPOSIT")) return pow(1 + SAFE_RATE, port_days(DEP_BASE, date) / 365.0);
    int i = uni_find((Universe *)u, sym); if (i < 0) return 0;
    int k = price_index(&u->s[i], date); if (k < 0) return 0;
    return u->s[i].close[k];
}

static Txn *insert(Portfolio *p, Txn *t) {          /* keeps the list newest first */
    Txn **pp = &p->head;
    while (*pp && (*pp)->date > t->date) pp = &(*pp)->next;
    t->next = *pp; *pp = t; p->n++;
    return t;
}

static Txn *make(Universe *u, int date, const char *sym, double amount, int kind) {
    Txn *t = calloc(1, sizeof *t);
    t->date = date; t->amount = amount; t->kind = kind; snprintf(t->sym, sizeof t->sym, "%s", sym);
    int i = strcmp(sym, "DEPOSIT") ? uni_find(u, sym) : -1;
    if (i >= 0) { int k = price_index(&u->s[i], date); if (k < 0) k = 0; t->price = u->s[i].close[k]; t->date = u->s[i].date[k]; }
    else t->price = port_price(u, "DEPOSIT", t->date);
    return t;
}

Txn *port_add(Portfolio *p, Universe *u, int date, const char *sym, double amount) {
    return insert(p, make(u, date, sym, amount, TXN_BUY));
}

/* Oldest first (buys before sells on the same day): the order money really moved. */
static int by_date(const void *a, const void *b) {
    const Txn *x = *(Txn *const *)a, *y = *(Txn *const *)b;
    if (x->date != y->date) return x->date < y->date ? -1 : 1;
    return x->kind - y->kind;
}
static Txn **chrono(const Portfolio *p, int *n) {
    Txn **v = malloc(sizeof *v * (size_t)(p->n + 1)); int k = 0;
    for (Txn *t = p->head; t; t = t->next) v[k++] = t;
    qsort(v, (size_t)k, sizeof *v, by_date);
    *n = k; return v;
}

/* Replays every transaction up to `date` (average-cost method).
 * Returns the number of symbols seen; `bad` counts sales bigger than the holding. */
static int replay(const Universe *u, const Portfolio *p, int date, Holding *out, int max, int *bad) {
    int n = 0, nt; if (bad) *bad = 0;
    Txn **v = chrono(p, &nt);
    for (int j = 0; j < nt; j++) {
        Txn *t = v[j]; if (t->date > date) break;
        int k = 0; while (k < n && strcmp(out[k].sym, t->sym)) k++;
        if (k == n) { if (n == max) continue; memset(&out[n], 0, sizeof out[n]); snprintf(out[n].sym, sizeof out[n].sym, "%s", t->sym); n++; }
        Holding *h = &out[k];
        double units = t->price > 0 ? t->amount / t->price : 0;
        if (t->kind == TXN_BUY) { h->units += units; h->invested += t->amount; continue; }
        if (units > h->units * 1.005 + 1e-9 && bad) (*bad)++;
        if (units > h->units) units = h->units;
        double cost = h->units > 0 ? h->invested * units / h->units : 0;
        h->realised += units * t->price - cost;
        h->units -= units; h->invested -= cost;
        if (h->units < 1e-9) { h->units = 0; h->invested = 0; }
    }
    free(v);
    for (int k = 0; k < n; k++) out[k].value = out[k].units * port_price(u, out[k].sym, date);
    return n;
}

double port_held_value(const Universe *u, const Portfolio *p, const char *sym, int date) {
    Holding hs[64]; int n = replay(u, p, date, hs, 64, NULL);
    for (int k = 0; k < n; k++) if (!strcmp(hs[k].sym, sym)) return hs[k].value;
    return 0;
}

bool port_valid(const Universe *u, const Portfolio *p) {
    for (Txn *t = p->head; t; t = t->next) {
        if (t->kind != TXN_SELL) continue;
        int bad; Holding hs[64]; replay(u, p, t->date, hs, 64, &bad);
        if (bad) return false;
    }
    return true;
}

/* Selling: you can only sell what you held on that day. Asking for (almost)
 * everything sells everything, so no crumbs of a share are left behind. */
Txn *port_sell(Portfolio *p, Universe *u, int date, const char *sym, double amount) {
    if (amount <= 0) return NULL;
    Txn *t = make(u, date, sym, amount, TXN_SELL);
    double held = port_held_value(u, p, sym, t->date);
    if (held <= 0 || amount > held * 1.005) { free(t); return NULL; }
    if (amount > held * 0.995) t->amount = held;
    insert(p, t);
    if (!port_valid(u, p)) { port_remove(p, t); return NULL; }   /* would break a later sale */
    return t;
}

bool port_remove(Portfolio *p, Txn *t) {
    for (Txn **pp = &p->head; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; free(t); p->n--; return true; }
    return false;
}

bool port_remove_checked(const Universe *u, Portfolio *p, Txn *t) {
    Txn **pp = &p->head; while (*pp && *pp != t) pp = &(*pp)->next;
    if (!*pp) return false;
    *pp = t->next; p->n--;                                   /* unlink, check, then free or put back */
    if (t->kind == TXN_BUY && !port_valid(u, p)) { t->next = *pp; *pp = t; p->n++; return false; }
    free(t); return true;
}

/* value of one transaction on `date`: what a purchase is worth now, or what a sale brought in */
double txn_value(const Universe *u, const Txn *t, int date) {
    if (date < t->date) return 0;
    if (t->kind == TXN_SELL) return t->amount;
    double px = port_price(u, t->sym, date);
    if (px <= 0 || t->price <= 0) return t->amount;
    return t->amount * px / t->price;
}

void port_totals(const Universe *u, const Portfolio *p, double *invested, double *value) {
    Holding hs[64]; int n = replay(u, p, port_today(u), hs, 64, NULL);
    double inv = 0, val = 0;
    for (int k = 0; k < n; k++) { inv += hs[k].invested; val += hs[k].value; }
    *invested = inv; *value = val;
}

double port_realised(const Universe *u, const Portfolio *p) {
    Holding hs[64]; int n = replay(u, p, port_today(u), hs, 64, NULL);
    double r = 0; for (int k = 0; k < n; k++) r += hs[k].realised;
    return r;
}

/* holdings you still own: cost and value per symbol, biggest first */
int port_holdings(const Universe *u, const Portfolio *p, Holding *out, int max) {
    Holding hs[64]; int all = replay(u, p, port_today(u), hs, 64, NULL), n = 0;
    for (int k = 0; k < all && n < max; k++) if (hs[k].units > 1e-9) out[n++] = hs[k];
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && out[j].value > out[j - 1].value; j--) { Holding x = out[j]; out[j] = out[j - 1]; out[j - 1] = x; }
    return n;
}

/* XIRR by Newton's method: the yearly rate r at which every rupee in (buys),
 * every rupee out (sales) and today's value balance:
 *   value + sum(cf * (1+r)^(days/365)) = 0,  cf = -amount for a buy, +amount for a sale */
double port_xirr(const Universe *u, const Portfolio *p, bool *ok) {
    double inv, val; port_totals(u, p, &inv, &val);
    *ok = false;
    bool bought = false; for (Txn *t = p->head; t; t = t->next) bought |= t->kind == TXN_BUY;
    if (!bought) return 0;
    int today = port_today(u);
    long span = 0; for (Txn *t = p->head; t; t = t->next) { long d = port_days(t->date, today); if (d > span) span = d; }
    if (span < 30) return 0;                                   /* too short to annualise honestly */
    double r = 0.1;
    for (int it = 0; it < 60; it++) {
        double f = val, df = 0;
        for (Txn *t = p->head; t; t = t->next) {
            double y = port_days(t->date, today) / 365.0, cf = t->kind == TXN_SELL ? t->amount : -t->amount;
            f += cf * pow(1 + r, y);
            df += cf * y * pow(1 + r, y - 1);
        }
        if (fabs(df) < 1e-9) break;
        double nr = r - f / df;
        if (nr <= -0.99) nr = -0.99;
        if (fabs(nr - r) < 1e-7) { r = nr; *ok = true; break; }
        r = nr;
    }
    if (!*ok) return 0;
    return r;
}

/* value and invested amount at n evenly spaced dates up to today (for the chart) */
int port_history(const Universe *u, const Portfolio *p, double *val, double *inv, int n) {
    if (!p->head) return 0;
    int first = p->head->date; for (Txn *t = p->head; t; t = t->next) if (t->date < first) first = t->date;
    const Stock *ix = &u->s[u->idx_in];
    int a = price_index(ix, first); if (a < 0) a = 0;
    int b = ix->n - 1; if (b <= a) b = a + 1;
    for (int k = 0; k < n; k++) {
        int idx = a + (int)((long)(b - a) * k / (n - 1)); if (idx >= ix->n) idx = ix->n - 1;
        int d = ix->date[idx]; double v = 0, iv = 0;
        Holding hs[64]; int nh = replay(u, p, d, hs, 64, NULL);
        for (int j = 0; j < nh; j++) { v += hs[j].value; iv += hs[j].invested; }
        val[k] = v; inv[k] = iv;
    }
    return n;
}

bool port_save(const Portfolio *p, const char *dir, const char *file) {
    char path[400]; snprintf(path, sizeof path, "%.300s/%s", dir, file);
    FILE *f = fopen(path, "w"); if (!f) return false;
    for (Txn *t = p->head; t; t = t->next) fprintf(f, "%d|%s|%.2f|%.6f|%c\n", t->date, t->sym, t->amount, t->price, t->kind == TXN_SELL ? 'S' : 'B');
    fclose(f); return true;
}

void port_load(Portfolio *p, const char *dir, const char *file) {
    port_free(p);
    char path[400], line[200]; snprintf(path, sizeof path, "%.300s/%s", dir, file);
    FILE *f = fopen(path, "r"); if (!f) return;
    Txn *tail = NULL;
    while (fgets(line, sizeof line, f)) {
        Txn t = { 0 };
        char kind = 'B';                                     /* older files have no 5th field: all buys */
        if (sscanf(line, "%d|%15[^|]|%lf|%lf|%c", &t.date, t.sym, &t.amount, &t.price, &kind) < 4) continue;
        t.kind = kind == 'S' ? TXN_SELL : TXN_BUY;
        if (!strcmp(t.sym, "DEPOSIT") && t.price < 1.5)       /* older files priced deposits at 1 */
            t.price = pow(1 + SAFE_RATE, port_days(DEP_BASE, t.date) / 365.0);
        Txn *n = malloc(sizeof *n); *n = t; n->next = NULL;
        if (tail) tail->next = n; else p->head = n;
        tail = n; p->n++;
    }
    fclose(f);
}
