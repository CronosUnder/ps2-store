#!/bin/bash
# Host (PC) test for ps2d's PlayStation Classic ("rx":"psn") disc jobs: a real
# PS2 Classic .pkg is served over local HTTP, the service downloads it and
# decrypts the disc image out of it into the PS5SX2 games folder (.bin for a
# raw-CD title, .iso for a DVD title) and drops the package.
#   PSN_PKG=<file.pkg> PSN_RAP=<16-byte RAP hex> [PSN_EXPECT_SIZE=31,298,064]
#   [PSN_EXPECT_EXT=.bin] bash tools/host-psn-test.sh
# Without PSN_PKG the test is skipped (exit 0).
set -e
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SVC="$ROOT/service"
T="${HOSTPSN_DIR:-/tmp/ps2store-psntest}"
PORT="${HOSTPSN_PORT:-34993}"
WWW_PORT="${HOSTPSN_WWW_PORT:-34994}"

if [ -z "$PSN_PKG" ] || [ -z "$PSN_RAP" ]; then
    echo "SKIP: set PSN_PKG=<PS2 Classic .pkg> and PSN_RAP=<32 hex> to run this test"
    exit 0
fi
EXT="${PSN_EXPECT_EXT:-.bin}"
SIZE="${PSN_EXPECT_SIZE:-31298064}"

rm -rf "$T"
mkdir -p "$T/data" "$T/www" "$T/emu/games"
cp "$PSN_PKG" "$T/www/classic.pkg"
PKGSZ=$(stat -c %s "$T/www/classic.pkg")

cat >"$T/data/catalog.jsonl" <<EOF
{"id":100001,"t":"Chess Challenger","v":[{"id":100001,"tid":"NPED00154","r":"EU PSN","sz":$PKGSZ,"d":"2004-01-16","ts":1074211200,"u":"http://127.0.0.1:$WWW_PORT/classic.pkg","rk":"none","cv":0,"k":"disc","rx":"psn","fn":"Chess Challenger (PSN Classic)","kl":"$PSN_RAP"}]}
EOF

gcc -std=c11 -O1 -g -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-format-truncation \
    -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
    -DSVC_PORT="$PORT" \
    -DDATA_ROOT="\"$T/data\"" \
    -DEMU_ROOT="\"$T/emu\"" \
    -DEMU_ROOT_EXT="\"$T/emu_ext\"" \
    -I"$SVC" -I"$SVC/vendor/cjson" \
    "$SVC/ps2d.c" "$SVC/ps2psn.c" "$SVC/vendor/cjson/cJSON.c" \
    -o "$T/ps2d_host" $(pkg-config --cflags --libs libcurl libarchive) -lcrypto -lpthread -lm

( cd "$T/www" && python3 - "$WWW_PORT" >/dev/null 2>&1 <<'PY'
import http.server, sys
class H(http.server.SimpleHTTPRequestHandler):
    # python maps .pkg to application/vnd.apple.installer+xml (ends in xml, which
    # the service treats as a web page) - serve it as the CDN does
    def guess_type(self, path):
        return "application/octet-stream" if str(path).endswith(".pkg") else super().guess_type(path)
    def log_message(self, *a):
        pass
http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
PY
) &
WPID=$!
"$T/ps2d_host" >"$T/service.out" 2>&1 &
SPID=$!
trap 'kill $SPID $WPID 2>/dev/null || true' EXIT
sleep 0.8

B="http://127.0.0.1:$PORT"
G="$T/emu/games"
fail() { echo "FAIL: $*"; echo "--- log:"; tail -60 "$T/data/service.log" 2>/dev/null; exit 1; }

echo "== status"; curl -s "$B/api/status"; echo
JID=$(curl -s -X POST -H 'Content-Type: application/json' -d '{"id":100001,"drive":"internal"}' "$B/api/download" \
      | node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>{try{const o=JSON.parse(s);console.log(o.id||0)}catch{console.log(0)}})")
[ "$JID" != "0" ] || fail "could not start the psn job"
ST=""
for i in $(seq 1 240); do
    sleep 0.5
    ST=$(curl -s "$B/api/job/$JID" | node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>{const o=JSON.parse(s);console.log(o.state+'|'+(o.error||''))})")
    case "${ST%%|*}" in done|failed|cancelled) break;; esac
done
echo "   job: $ST"
[ "${ST%%|*}" = "done" ] || fail "psn job did not finish: $ST"

OUT="$G/Chess Challenger (PSN Classic)$EXT"
[ -f "$OUT" ] || fail "disc image missing: $OUT (games: $(ls "$G"))"
GOT=$(stat -c %s "$OUT")
[ "$GOT" = "$SIZE" ] || fail "disc image size $GOT != $SIZE"
[ -z "$(ls -A "$T/data/tmp" 2>/dev/null)" ] || fail "temp part left behind: $(ls "$T/data/tmp")"
echo "== image: $OUT ($GOT bytes)"
if [ "$EXT" = ".bin" ]; then
    head -c 12 "$OUT" | od -An -tx1 | grep -q '00 ff ff ff ff ff ff ff ff ff ff 00' || fail "not a raw 2352 CD image"
fi
echo "== ps2d log (psn)"; grep -E 'job .*psn|psn classic|disc done' "$T/data/service.log" || true
echo "PSN_TEST_OK"
