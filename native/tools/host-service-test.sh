#!/bin/bash
# Host (PC) sanity test for the ps2d service: compiles ps2d.c with the host gcc,
# runs it against a fake PS5SX2 tree + temp data dir and exercises the API.
#   bash tools/host-service-test.sh [game-uid]
# Needs: gcc, libcurl + libarchive dev, node (for JSON checks).
set -e
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SVC="$ROOT/service"
T="${HOSTTEST_DIR:-/tmp/ps2store-hosttest}"
PORT="${HOSTTEST_PORT:-34998}"
UID_="${1:-}"

rm -rf "$T"
mkdir -p "$T/data" "$T/emu/games"
cp "$ROOT/../data/catalog.jsonl" "$T/data/catalog.jsonl"

gcc -std=c11 -O1 -g -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-format-truncation \
    -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
    -DSVC_PORT="$PORT" \
    -DDATA_ROOT="\"$T/data\"" \
    -DEMU_ROOT="\"$T/emu\"" \
    -DEMU_ROOT_EXT="\"$T/emu_ext\"" \
    -I"$SVC" -I"$SVC/vendor/cjson" \
    "$SVC/ps2d.c" "$SVC/ps2psn.c" "$SVC/vendor/cjson/cJSON.c" \
    -o "$T/ps2d_host" $(pkg-config --cflags --libs libcurl libarchive) -lcrypto -lpthread -lm

"$T/ps2d_host" >"$T/service.out" 2>&1 &
SPID=$!
trap 'kill $SPID 2>/dev/null || true' EXIT
sleep 0.8

B="http://127.0.0.1:$PORT"
echo "== status"; curl -s "$B/api/status"; echo
echo "== categories"; curl -s "$B/api/categories"; echo
echo "== catalog cat=0 limit=3"; curl -s "$B/api/catalog?cat=0&limit=3"; echo
echo "== catalog search"
curl -s "$B/api/catalog?cat=0&q=god+of+war&limit=3"; echo
echo "== game (first item of above)"
GID=$(curl -s "$B/api/catalog?cat=0&q=god+of+war&limit=1" | node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>console.log(JSON.parse(s).items[0].id))")
curl -s "$B/api/game/$GID"; echo
echo "== cover $GID"
curl -s -o "$T/cover.jpg" -w 'http %{http_code} bytes %{size_download}\n' "$B/api/cover/$GID"
echo "== installed"; curl -s "$B/api/installed"; echo
if [ -n "$UID_" ]; then
    echo "== download $UID_"
    curl -s -X POST -H 'Content-Type: application/json' -d "{\"id\":$UID_,\"drive\":\"internal\"}" "$B/api/download"; echo
    for i in $(seq 1 600); do
        sleep 2
        J=$(curl -s "$B/api/jobs")
        ST=$(echo "$J" | node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>{const j=JSON.parse(s).jobs;console.log(j.length?j[0].state+' '+j[0].got+'/'+j[0].total:'none')})")
        echo "  [$i] $ST"
        case "$ST" in done*|failed*|cancelled*) echo "$J"; break;; esac
    done
    echo "== emulator games folder"; ls -la "$T/emu/games"
    echo "== catalog state now"; curl -s "$B/api/catalog?cat=1&limit=3"; echo
fi
echo "== service log"; tail -30 "$T/data/service.log" 2>/dev/null
