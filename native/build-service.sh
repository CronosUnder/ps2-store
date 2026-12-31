#!/bin/bash
# Build ps2d.elf (the console-side service payload for PS2 Store, PPSA99421)
# and place it in the native title package so the SDL app can start it through
# elfldr (port 9021).
set -e
# Firmware 14.00-14.42 needs the SDK build with the 14.x kernel offsets. The
# plain /opt/ps5-payload-sdk produces payloads that die before main() on 14.x
# (that is what broke every update from v0.3.9 on for 14.x users).
if [ -z "$PS5_PAYLOAD_SDK" ]; then
    if [ -d /opt/ps5-payload-sdk-14 ]; then PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk-14; else PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk; fi
fi
export PS5_PAYLOAD_SDK
SDK="$PS5_PAYLOAD_SDK"
HB="$SDK/target/user/homebrew"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SVC="$ROOT/service"
BUILD="$ROOT/build/svc"
PKG="$ROOT/package/PPSA99421"
mkdir -p "$BUILD" "$PKG"

# the C version strings must match package.json (see build.sh)
PKG_VER=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["version"])' "$ROOT/package.json")
APP_VER=$(sed -n 's/^#define APP_VERSION "\(.*\)"$/\1/p' "$ROOT/src/app.h")
SVC_VER=$(sed -n 's/^#define SVC_VERSION "\(.*\)"$/\1/p' "$SVC/ps2d.c")
if [ "$PKG_VER" != "$APP_VER" ] || [ "$PKG_VER" != "$SVC_VER" ]; then
    echo "version mismatch: package.json=$PKG_VER app.h APP_VERSION=$APP_VER ps2d.c SVC_VERSION=$SVC_VER" >&2
    exit 1
fi

# keep sce_sys/param.json contentVersion in sync with package.json version
python3 "$ROOT/tools/sync_param.py"

CFLAGS="-std=c11 -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-format-truncation -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$SVC -I$SVC/vendor/cjson -I$HB/include"

CC="$SDK/bin/prospero-clang"
for f in ps2d ps2psn rwlock_shim dns_bound dns_wrap; do
    echo "compiling $f.c..."
    "$CC" $CFLAGS -c "$SVC/$f.c" -o "$BUILD/$f.o"
done
"$CC" -c "$SVC/vendor/cjson/cJSON.c" -O2 -w -I"$SVC/vendor/cjson" -o "$BUILD/cJSON.o"

echo "linking ps2d.elf..."
"$CC" -O2 "$BUILD/ps2d.o" "$BUILD/ps2psn.o" "$BUILD/rwlock_shim.o" "$BUILD/dns_bound.o" "$BUILD/dns_wrap.o" "$BUILD/cJSON.o" \
    -o "$BUILD/ps2d.elf" \
    -Wl,--wrap=getaddrinfo \
    -Wl,--wrap=pthread_rwlock_init -Wl,--wrap=pthread_rwlock_destroy \
    -Wl,--wrap=pthread_rwlock_rdlock -Wl,--wrap=pthread_rwlock_wrlock -Wl,--wrap=pthread_rwlock_tryrdlock -Wl,--wrap=pthread_rwlock_trywrlock \
    -Wl,--wrap=pthread_rwlock_unlock \
    -L"$HB/lib" -lcurl -lpsl -lssl -lcrypto -lzstd -larchive -llzma -lbz2 -lz -lpthread -lm
ls -l "$BUILD/ps2d.elf"
cp "$BUILD/ps2d.elf" "$PKG/ps2d.elf"
echo "built: $PKG/ps2d.elf"

echo "building updater.elf..."
"$CC" -std=c11 -O2 -Wall -Wextra -Wno-unused-function -o "$BUILD/updater.elf" "$ROOT/updater.c" \
    -lSceUserService -lSceSystemService -lSceSysmodule -lSceNet -lSceNotification
ls -l "$BUILD/updater.elf"
cp "$BUILD/updater.elf" "$PKG/updater.elf"
echo "built: $PKG/updater.elf"
