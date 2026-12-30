#!/bin/bash
# Build the native PS2 Store app (PPSA99421).
#
# Run inside WSL where the PS5 payload SDK lives (from the repo root or native/):
#   bash native/build.sh
# then deploy from Windows:
#   powershell -File native\tools\deploy.ps1 -Host_ <console-ip>
#
# Needs: /opt/ps5-payload-sdk (pacbrew ps5-payload-dev) and the homebrew SDL2 /
# SDL2_ttf / SDL2_image archives in its target/user/homebrew, llvm-21 / lld-21,
# clang++ + zlib, python3. The title pipeline (ps5-pie.ld + app_crt.cpp +
# ps5-native-tool) comes from Ken/BlackBearReloaded's ps5-homebrew-ui /
# ps5-native-app-boilerplate (GPL-3.0-or-later).
set -e
# Use the firmware 14.00-14.42 capable SDK build (see build-service.sh).
if [ -z "$PS5_PAYLOAD_SDK" ]; then
    if [ -d /opt/ps5-payload-sdk-14 ]; then PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk-14; else PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk; fi
fi
export PS5_PAYLOAD_SDK
SDK="$PS5_PAYLOAD_SDK"
HB="$SDK/target/user/homebrew"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$ROOT/src"
BUILD="$ROOT/build"
PKG="$ROOT/package/PPSA99421"
P5="$ROOT/tools/ps5app"

mkdir -p "$BUILD/obj" "$BUILD/host" "$PKG"

# 0a. the C version strings must match package.json (ActionSTORE Switch v2.9.22
#     shipped with unbumped APP_VERSION/SVC_VERSION and deadlocked its updater)
PKG_VER=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["version"])' "$ROOT/package.json")
APP_VER=$(sed -n 's/^#define APP_VERSION "\(.*\)"$/\1/p' "$SRC/app.h")
SVC_VER=$(sed -n 's/^#define SVC_VERSION "\(.*\)"$/\1/p' "$ROOT/service/ps2d.c")
if [ "$PKG_VER" != "$APP_VER" ] || [ "$PKG_VER" != "$SVC_VER" ]; then
    echo "version mismatch: package.json=$PKG_VER app.h APP_VERSION=$APP_VER ps2d.c SVC_VERSION=$SVC_VER" >&2
    exit 1
fi

# 0. sync sce_sys/param.json contentVersion from package.json version
python3 "$ROOT/tools/sync_param.py"

# bundled third-party extras (elfldr loader, see extras/README.txt)
cp -r "$ROOT/extras" "$PKG/"

# bundle the catalogue into the package (built by catalog/build_catalog.mjs)
mkdir -p "$ROOT/data"
if [ -f "$ROOT/../data/catalog.jsonl" ]; then
    cp "$ROOT/../data/catalog.jsonl" "$PKG/catalog.jsonl"
    cp "$ROOT/../data/catalog.jsonl" "$ROOT/data/catalog.jsonl"
fi

# fonts (embedded Inter family, SIL Open Font License)
FONTS_DIR="$ROOT/assets/fonts"
if [ ! -f "$SRC/fonts.h" ] || [ "$FONTS_DIR/Inter-SemiBold.ttf" -nt "$SRC/fonts.h" ]; then
    python3 "$ROOT/tools/embed_fonts.py" "$FONTS_DIR" "$SRC/fonts.h"
fi

# 1. host tool: ps5-native-tool (PIE -> PS5 ELF converter + fself signer)
if [ ! -x "$BUILD/host/ps5-native-tool" ]; then
    for n in native_app_builder self_container elf_object sce_module_writer; do
        clang++ -std=c++20 -O2 -Wall -Wextra -c "$P5/$n.cpp" -o "$BUILD/host/$n.o"
    done
    clang++ "$BUILD/host/native_app_builder.o" "$BUILD/host/self_container.o" \
        "$BUILD/host/elf_object.o" "$BUILD/host/sce_module_writer.o" \
        -lz -o "$BUILD/host/ps5-native-tool"
fi

# 2b. link-only stub for libSceCommonDialog (no SDK stub): the system's dialogs
#     (the IME keyboard among them) won't start until sceCommonDialogInitialize()
#     has been called once and the function is an ordinary import of the title.
STUBS="$BUILD/stubs"
mkdir -p "$STUBS"
"$SDK/bin/prospero-clang" -std=c11 -O2 -fPIC -nostdlib \
    -c "$ROOT/tools/stubs/libSceCommonDialog.c" -o "$BUILD/obj/libSceCommonDialog_stub.o"
"$SDK/bin/prospero-lld" -m elf_x86_64 -T "$SDK/ldscripts/elf_x86_64.x" --eh-frame-hdr \
    -z max-page-size=0x4000 --shared -soname libSceCommonDialog.sprx \
    -o "$STUBS/libSceCommonDialog.so" "$BUILD/obj/libSceCommonDialog_stub.o" --hash-style=gnu

# 2c. compile the app
CFLAGS="-std=c11 -O2 -Wall -Wextra -Wno-unused-function -ffunction-sections -fdata-sections -I$SRC -I$HB/include -I$HB/include/SDL2"
for f in main core input draw ui net json compat fcntl_shim app_heap audio; do
    "$SDK/bin/prospero-clang" $CFLAGS -c "$SRC/$f.c" -o "$BUILD/obj/$f.o"
done
"$SDK/bin/prospero-clang++" -std=c++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections \
    -c "$P5/app_crt.cpp" -o "$BUILD/obj/app_crt.o"
"$SDK/bin/prospero-clang++" -std=c++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections \
    -c "$P5/app_cpp_runtime.cpp" -o "$BUILD/obj/app_cpp_runtime.o"

# 3. link the PIE in the title linker layout (text / rodata / relro / data / dynamic)
"$SDK/bin/prospero-lld" -T "$P5/ps5-pie.ld" --eh-frame-hdr \
    --wrap=malloc --wrap=calloc --wrap=realloc --wrap=free --wrap=posix_memalign --wrap=malloc_usable_size \
    --wrap=pthread_rwlock_init --wrap=pthread_rwlock_destroy \
    --wrap=pthread_rwlock_rdlock --wrap=pthread_rwlock_wrlock --wrap=pthread_rwlock_tryrdlock --wrap=pthread_rwlock_trywrlock \
    --wrap=pthread_rwlock_unlock --wrap=fcntl \
    --wrap=sceImeDialogInit --wrap=sceImeDialogGetStatus \
    --version-script "$P5/app-symbols.map" -e _start -o "$BUILD/llvm-pie.elf" \
    "$BUILD/obj/app_crt.o" "$BUILD/obj/app_cpp_runtime.o" \
    "$BUILD/obj/main.o" "$BUILD/obj/core.o" "$BUILD/obj/input.o" "$BUILD/obj/draw.o" \
    "$BUILD/obj/ui.o" "$BUILD/obj/net.o" "$BUILD/obj/json.o" "$BUILD/obj/compat.o" "$BUILD/obj/fcntl_shim.o" "$BUILD/obj/app_heap.o" "$BUILD/obj/audio.o" \
    --start-group \
        "$HB/lib/libSDL2_ttf.a" "$HB/lib/libSDL2_image.a" "$HB/lib/libSDL2.a" \
        "$HB/lib/libfreetype.a" "$HB/lib/libpng16.a" "$HB/lib/libjpeg.a" \
        "$HB/lib/libwebp.a" "$HB/lib/libwebpdemux.a" "$HB/lib/libz.a" "$HB/lib/libbz2.a" "$HB/lib/libm.a" \
        -L"$HB/lib" -lcurl -lpsl -lssl -lcrypto -lzstd -llzma -lz \
        -L"$SDK/target/lib" -lpthread \
    --end-group \
    "$STUBS/libSceCommonDialog.so" \
    --as-needed "$SDK"/target/lib/*.so

# 4. PIE -> SCE executable ELF (ET_SCE_DYNEXEC, SCE dynamic imports, ORBI procparam)
"$BUILD/host/ps5-native-tool" link --in "$BUILD/llvm-pie.elf" --out "$BUILD/eboot.elf" \
    --stub-dir "$SDK/target/lib" --stub "$STUBS/libSceCommonDialog.so" \
    --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf

# 5. fake-SELF sign -> eboot.bin
"$BUILD/host/ps5-native-tool" self --sign --in "$BUILD/eboot.elf" --out "$PKG/eboot.bin" --magic 0x1D3D154F

echo "built:"
ls -l "$BUILD/llvm-pie.elf" "$BUILD/eboot.elf" "$PKG/eboot.bin"
"$BUILD/host/ps5-native-tool" self --inspect --file "$PKG/eboot.bin"
