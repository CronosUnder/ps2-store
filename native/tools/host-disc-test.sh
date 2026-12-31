#!/bin/bash
# Host (PC) test for ps2d's disc/archive jobs ("k":"disc"): download a zip/7z from a
# local HTTP server, extract the disc image safely into the PS5SX2 games folder,
# delete the archive, report state, and remove it again.
#   bash tools/host-disc-test.sh
set -e
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SVC="$ROOT/service"
T="${HOSTDISC_DIR:-/tmp/ps2store-disctest}"
PORT="${HOSTDISC_PORT:-34991}"
WWW_PORT="${HOSTDISC_WWW_PORT:-34992}"
rm -rf "$T"
mkdir -p "$T/data" "$T/www" "$T/emu/games" "$T/src"

# --- build the sample archives -------------------------------------------------------
python3 - "$T" <<'PY'
import os, sys, zipfile
T = sys.argv[1]
def mkzip(name, entries):
    with zipfile.ZipFile(os.path.join(T, "www", name), "w", zipfile.ZIP_DEFLATED) as z:
        for path, data in entries.items():
            z.writestr(path, data)
mkzip("iso.zip", {"IsoFolder/Test Iso Game.iso": b"ISO" * 5000, "readme.txt": b"hello"})
mkzip("bin.zip", {"Test Bin Game (USA).bin": b"DATA" * 20000, "Test Bin Game (USA) (Track 2).bin": b"T2" * 100,
                  "Test Bin Game (USA).cue": b"FILE \"Test Bin Game (USA).bin\" BINARY", "Vimm's Lair.txt": b"notes"})
mkzip("multi.zip", {"Multi Game/Disc 1.iso": b"AAA" * 1000, "Multi Game/Disc 2.iso": b"BBB" * 3000})
mkzip("evil.zip", {"../evil.txt": b"pwned", "Evil Game.iso": b"ISO" * 100})
mkzip("noimg.zip", {"readme.txt": b"no image here", "notes/other.txt": b"x"})
PY
mkdir -p "$T/src/7z/My 7z Game"
printf 'SEVENZIPISO' > "$T/src/7z/My 7z Game/My 7z Game (Europe).iso"
( cd "$T/src/7z" && 7z a -t7z -bso0 -bsp0 "$T/www/sevenz.7z" "My 7z Game" >/dev/null )

printf 'CHDFAKEIMAGE' > "$T/www/Test Chd Game (USA).chd"

cat >"$T/data/catalog.jsonl" <<EOF
{"id":100001,"t":"Test Iso Game","v":[{"id":100001,"tid":"SLUS-20001","r":"US","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/iso.zip","rk":"none","cv":0,"k":"disc","rx":"direct","fn":"Test Iso Game"}]}
{"id":100002,"t":"Test Bin Game","v":[{"id":100002,"tid":"SLUS-20002","r":"US","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/bin.zip","rk":"none","cv":0,"k":"disc","rx":"direct","fn":"Test Bin Game (USA)"}]}
{"id":100003,"t":"Multi Game","v":[{"id":100003,"tid":"SLUS-20003","r":"US D1","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/multi.zip","rk":"none","cv":0,"k":"disc","rx":"direct","fn":"Multi Game (Disc 1)"}]}
{"id":100004,"t":"Evil Game","v":[{"id":100004,"tid":"SLUS-20004","r":"US","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/evil.zip","rk":"none","cv":0,"k":"disc","rx":"direct","fn":"Evil Game"}]}
{"id":100005,"t":"My 7z Game","v":[{"id":100005,"tid":"SLES-20005","r":"EU","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/sevenz.7z","rk":"none","cv":0,"k":"disc","rx":"direct","fn":"My 7z Game (Europe)"}]}
{"id":100006,"t":"No Image Game","v":[{"id":100006,"tid":"SLUS-20006","r":"US","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/noimg.zip","rk":"none","cv":0,"k":"disc","rx":"direct","fn":"No Image Game"}]}
{"id":100007,"t":"Chd Mirror Game","v":[{"id":100007,"tid":"SLUS-20007","r":"US","sz":1000,"d":"","ts":0,"u":"http://127.0.0.1:$WWW_PORT/not-a-vault-page","rk":"none","cv":0,"k":"disc","rx":"vimm","fn":"Chd Mirror Game (USA)","mu":"http://127.0.0.1:$WWW_PORT/Test%20Chd%20Game%20(USA).chd","mn":"chd"}]}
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

( cd "$T/www" && python3 -m http.server "$WWW_PORT" >/dev/null 2>&1 ) &
WPID=$!
"$T/ps2d_host" >"$T/service.out" 2>&1 &
SPID=$!
trap 'kill $SPID $WPID 2>/dev/null || true' EXIT
sleep 0.8

B="http://127.0.0.1:$PORT"
G="$T/emu/games"
fail() { echo "FAIL: $*"; echo "--- log:"; tail -60 "$T/data/service.log" 2>/dev/null; exit 1; }

wait_job() { # uid -> echoes final state
    local uid="$1" jid st
    jid=$(curl -s -X POST -H 'Content-Type: application/json' -d "{\"id\":$uid}" "$B/api/download" | node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>{try{const o=JSON.parse(s);console.log(o.id||0)}catch{console.log(0)}})")
    [ "$jid" != "0" ] || fail "could not start job for $uid"
    for i in $(seq 1 80); do
        sleep 0.25
        local J
        J=$(curl -s "$B/api/job/$jid")
        st=$(echo "$J" | node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>{const o=JSON.parse(s);console.log(o.state+'|'+o.error)})")
        case "${st%%|*}" in done|failed|cancelled) echo "$st"; return 0;; esac
    done
    echo "timeout|"; return 1
}

echo "== status"; curl -s "$B/api/status"; echo
echo "== catalog"; curl -s "$B/api/catalog?cat=0&limit=20"; echo

echo "== 1) zip with <folder>/<name>.iso -> games/Test Iso Game.iso"
R=$(wait_job 100001); echo "   job: $R"
[[ "$R" == done* ]] || fail "iso zip job: $R"
[ -f "$G/Test Iso Game.iso" ] || fail "iso not moved into games folder"
[ ! -d "$G/Test Iso Game" ] || fail "folder wrapper should not be kept"
[ -z "$(ls "$T/data/tmp" 2>/dev/null)" ] || fail "archive part left in tmp: $(ls $T/data/tmp)"
G1=$(curl -s "$B/api/game/100001"); echo "   game: $G1"
echo "$G1" | grep -q '"state":1' || fail "state should be 1 after extraction"
echo "$G1" | grep -q '"k":"disc"' || fail "k:disc missing"

echo "== 2) raw CD dump (.bin + Track 2 + .cue) -> games/Test Bin Game (USA).bin (data track)"
R=$(wait_job 100002); echo "   job: $R"
[[ "$R" == done* ]] || fail "bin zip job: $R"
[ -f "$G/Test Bin Game (USA).bin" ] || fail "bin not moved into games folder"
[ ! -e "$G/Test Bin Game (USA) (Track 2).bin" ] || fail "audio track copied"
[ "$(stat -c %s "$G/Test Bin Game (USA).bin")" = "80000" ] || fail "wrong bin picked (audio track?)"

echo "== 3) multi-file iso archive -> the largest iso wins"
R=$(wait_job 100003); echo "   job: $R"
[[ "$R" == done* ]] || fail "multi job: $R"
[ -f "$G/Multi Game (Disc 1).iso" ] || fail "iso not placed"
[ "$(stat -c %s "$G/Multi Game (Disc 1).iso")" = "9000" ] || fail "did not pick the largest iso"

echo "== 4) archive with a ../ path must be refused"
R=$(wait_job 100004); echo "   job: $R"
[[ "$R" == failed* ]] || fail "evil archive should fail: $R"
echo "$R" | grep -q 'unsafe path' || fail "wrong failure: $R"
[ ! -e "$T/evil.txt" ] && [ ! -e "$G/../evil.txt" ] || fail "path traversal wrote a file"
[ ! -e "$G/Evil Game.iso" ] || fail "evil archive left an image"
[ ! -e "$G/.ps2store-tmp-4" ] || fail "staging dir left behind after failure"

echo "== 5) 7z archive -> games/My 7z Game (Europe).iso"
R=$(wait_job 100005); echo "   job: $R"
[[ "$R" == done* ]] || fail "7z job: $R"
[ -f "$G/My 7z Game (Europe).iso" ] || fail "7z iso missing"
[ -z "$(ls "$T/data/tmp" 2>/dev/null)" ] || fail "7z archive part left in tmp"

echo "== 6) archive without a disc image fails cleanly"
R=$(wait_job 100006); echo "   job: $R"
[[ "$R" == failed* ]] || fail "no-image archive should fail: $R"
echo "$R" | grep -q 'no PS2 disc image' || fail "wrong failure: $R"

echo "== 6b) mirror .chd (variant mu, rx vimm): the image lands without unpacking"
R=$(wait_job 100007); echo "   job: $R"
[[ "$R" == done* ]] || fail "chd mirror job: $R"
[ -f "$G/Chd Mirror Game (USA).chd" ] || fail "chd not moved into games folder"
[ "$(stat -c %s "$G/Chd Mirror Game (USA).chd")" = "12" ] || fail "wrong chd size"
[ -z "$(ls "$T/data/tmp" 2>/dev/null)" ] || fail "chd part left in tmp"
curl -s -X POST "$B/api/remove/100007" >/dev/null

echo "== 7) second download of a game already in the games folder -> 409"
curl -s -X POST -H 'Content-Type: application/json' -d '{"id":100001}' "$B/api/download" -w "  http=%{http_code}\n"

echo "== 8) catalog st=1 + installed list"
curl -s "$B/api/catalog?cat=1&limit=20"; echo
curl -s "$B/api/installed"; echo

echo "== 9) remove -> only that title's files go"
curl -s -X POST "$B/api/remove/100001"; echo
[ ! -e "$G/Test Iso Game.iso" ] || fail "iso survived remove"
[ -e "$G/Test Bin Game (USA).bin" ] || fail "another title's bin vanished on remove"
curl -s -X POST "$B/api/remove/100002"; echo
[ ! -e "$G/Test Bin Game (USA).bin" ] || fail "bin survived remove"
curl -s -X POST "$B/api/remove/100003"; echo
[ ! -e "$G/Multi Game (Disc 1).iso" ] || fail "multi iso survived remove"
curl -s -X POST "$B/api/remove/100005"; echo
[ ! -e "$G/My 7z Game (Europe).iso" ] || fail "7z iso survived remove"
[ -z "$(ls -A "$G" 2>/dev/null)" ] || fail "games folder not empty after removes: $(ls -A $G)"

echo "== service log tail"; tail -20 "$T/data/service.log"
echo "ALL GOOD"
