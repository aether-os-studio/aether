#!/bin/sh
set -eu
src=$(realpath "$1")
sysroot=$(realpath "$2")
sdk="$sysroot/usr/lib/jdk-sdk"
out=$(realpath -m "$3")
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tools=$(realpath "$recipe/../../tools")
AETHER_ARCH=x86_64
. "$tools/toolchain.sh" "$AETHER_ARCH"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$out" "$work/objects"
cd "$work"
cc -O2 "$src/native-tools/bsincgen.c" -lm -o bsincgen
./bsincgen bsinc_inc.h
cp -R "$src/Alc" "$src/OpenAL32" "$src/common" "$src/include" .
for patch_file in "$recipe"/patches/*.patch; do
    patch --batch -p1 -i "$patch_file"
done
sed -e 's/${LIB_VERSION}/1.19.1/' -e 's/${GIT_BRANCH}/Aether/' \
    -e 's/${GIT_COMMIT_HASH}/release/' "$src/version.h.in" > version.h
for file in common/*.c OpenAL32/*.c Alc/*.c Alc/effects/*.c Alc/filters/*.c \
            Alc/mixer/mixer_c.c Alc/mixer/mixer_sse.c Alc/mixer/mixer_sse2.c \
            Alc/backends/base.c Alc/backends/loopback.c "$recipe/"*.c \
            "$recipe/../native-media/"*.c; do
    case "$file" in common/threads.c) continue ;; esac
    [ -f "$file" ] || continue
    pool_add "$sdk/bin/clang" -std=gnu11 -O2 -fPIC -fvisibility=hidden -femulated-tls \
        -D__aether__=1 -DNDEBUG -DAL_BUILD_LIBRARY -DAL_ALEXT_PROTOTYPES -ffp-contract=off \
        -I. -Iinclude -Icommon -IOpenAL32/Include -IAlc -I"$recipe" \
        -I"$recipe/../native-media" -I"$recipe/../pipewire" \
        -isystem "$sdk/include" -isystem "$sysroot/usr/include" \
        -c "$file" -o "objects/${file##*/}.o"
done
pool_drain
ld.lld -shared -z defs -z now -z relro --hash-style=sysv -soname libopenal.so \
    -o "$out/libopenal.so" objects/*.o -L"$sdk/lib" -L"$sysroot/usr/lib" \
    -l:libaether-c.so.1 -l:libm.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
