#!/bin/sh
set -eu
src=$(realpath "$1")
sysroot=$(realpath "$2")
sdk="$sysroot/usr/lib/jdk-sdk"
out=$(realpath -m "$3")
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
AETHER_ARCH=x86_64
. "$recipe/../../tools/toolchain.sh" "$AETHER_ARCH"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$out" "$work/objects"
cd "$work"
cp -R "$src/src" "$src/include" .
flags=
libraries=
if [ "${SDL_WAYLAND:-0}" = 1 ]; then
    flags=-DSDL_AETHER_WAYLAND
    libraries="-l:libwayland-client.so.0 -l:libwayland-egl.so.1 -l:libwayland-cursor.so.0 -l:libport.so.1"
    if [ "${SDL_WESTON:-0}" = 1 ]; then
        flags="$flags -DSDL_AETHER_WESTON -I$sysroot/usr/include/cairo"
        libraries="--exclude-libs=libtoytoolkit.a -ltoytoolkit -l:libcairo.so.2 -l:libpng16.so.16 -l:libpixman-1.so.0 $libraries"
    fi
    scanner=$sysroot/usr/libexec/wayland-scanner
    for protocol in xdg-shell relative-pointer-unstable-v1 pointer-constraints-unstable-v1; do
        xml=$src/wayland-protocols/$protocol.xml
        "$scanner" client-header "$xml" "src/$protocol.h"
        "$scanner" private-code "$xml" "src/$protocol.c"
    done
    patch --batch -p1 -i "$recipe/wayland-vulkan.patch"
    "$sdk/bin/clang" -std=gnu11 -O2 -fPIC -ffreestanding -fvisibility=hidden \
        -D__aether__=1 -I"$sysroot/usr/include/aether/port" -I"$sysroot/usr/include" \
        -c "$recipe/wayland-io.c" -o objects/wayland-io.o
fi
for patch_file in "$recipe"/patches/*.patch; do
    patch --batch -p1 -i "$patch_file"
done
for file in src/*.c src/atomic/*.c src/audio/*.c src/camera/*.c src/core/*.c src/cpuinfo/*.c \
            src/events/*.c src/io/*.c src/io/generic/*.c src/filesystem/*.c src/gpu/*.c \
            src/joystick/*.c src/haptic/*.c src/hidapi/*.c src/locale/*.c src/main/*.c \
            src/main/generic/*.c src/misc/*.c src/power/*.c src/render/*.c src/render/software/*.c \
            src/sensor/*.c src/stdlib/*.c src/libm/*.c src/storage/*.c src/storage/generic/*.c \
            src/thread/*.c src/thread/generic/SDL_syscond.c src/thread/generic/SDL_sysrwlock.c \
            src/time/*.c src/timer/*.c src/video/*.c src/video/yuv2rgb/*.c \
            src/camera/dummy/*.c src/process/*.c src/process/dummy/*.c src/dialog/*.c \
            src/dialog/dummy/*.c src/tray/*.c src/tray/dummy/*.c src/misc/dummy/*.c \
            src/filesystem/dummy/SDL_sysfsops.c src/locale/dummy/*.c src/joystick/dummy/*.c \
            src/haptic/dummy/*.c src/sensor/dummy/*.c "$recipe/"*.c "$recipe/../native-media/"*.c; do
    [ -f "$file" ] || continue
    case "$file" in */wayland-io.c) continue;; esac
    obj=$(printf '%s' "$file" | tr '/' '_')
    pool_add "$sdk/bin/clang" -std=gnu11 -O2 -fPIC -fvisibility=hidden -femulated-tls \
        -D__aether__=1 $flags -DNDEBUG -DSDL_BUILDING_LIBRARY -I"$recipe" -Isrc -Iinclude \
        -I"$recipe/../native-media" -I"$recipe/../pipewire" \
        -isystem "$sdk/include" -isystem "$sysroot/usr/include" \
        -c "$file" -o "objects/$obj.o"
done
pool_drain
ld.lld --error-limit=0 -shared -z defs -z now -z relro --hash-style=sysv -soname libSDL3.so \
    -o "$out/libSDL3.so" objects/*.o -L"$sdk/lib" -L"$sysroot/usr/lib" \
    -l:libaether-c.so.1 $libraries -l:libm.so.1 -l:libdriver.so.1 -l:libdevice.so.1 \
    -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
