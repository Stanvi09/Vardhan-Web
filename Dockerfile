# Vardhan on Render: a small C web server that serves the landing page and the
# browser app (already built into site/ by web/build.sh) and relays prices,
# news and AI requests.
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev curl ca-certificates gzip \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /srv
COPY server/server.c server/server.c
RUN gcc -std=c11 -O2 -Wall -o /usr/local/bin/vardhan-server server/server.c
COPY site site
# compress once at build time; the server sends the .gz copy to browsers that accept it
RUN find site -type f \( -name '*.html' -o -name '*.js' -o -name '*.wasm' -o -name '*.data' -o -name '*.svg' \) -exec gzip -k -9 {} \;
ENV PORT=10000
EXPOSE 10000
CMD ["vardhan-server", "site"]
