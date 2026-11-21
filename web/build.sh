#!/bin/sh
# Builds the browser version of Vardhan into site/app/ (needs Emscripten: emcc).
# The same C code as the desktop app; raylib for the web is bundled.
set -e
cd "$(dirname "$0")/.."
CORE="src/ds.c src/data.c src/profile.c src/risk.c src/advisor.c src/assistant.c src/backtest.c src/users.c src/portfolio.c src/alerts.c src/net.c third_party/cjson/cJSON.c"
APP="src/ui.c src/app.c src/scr_home.c src/scr_plan.c src/scr_ask.c src/scr_explore.c src/scr_friend.c src/scr_proof.c src/scr_hood.c src/scr_settings.c src/paper.c src/brand.c src/login.c src/scr_alerts.c src/report.c"
mkdir -p site/app
emcc -std=gnu11 -O2 -Wall -pthread \
  -Iinclude -Ithird_party/cjson -Ithird_party/raylib/include -DPLATFORM_WEB \
  $CORE $APP web/compat.c third_party/raylib/web/lib/libraylib.a \
  -sUSE_GLFW=3 -sFETCH=1 -sPTHREAD_POOL_SIZE=3 -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=134217728 \
  -sTOTAL_STACK=1048576 -sDEFAULT_PTHREAD_STACK_SIZE=1048576 -sFORCE_FILESYSTEM=1 -lidbfs.js \
  --preload-file assets/fonts@/assets/fonts --preload-file data/analysis@/seed/analysis \
  -o site/app/vardhan.js
# the page around it (written here rather than by emcc, which keeps it readable)
sed 's#{{{ SCRIPT }}}#<script async src="vardhan.js"></script>#' web/shell.html > site/app/index.html
echo "Built site/app/"
