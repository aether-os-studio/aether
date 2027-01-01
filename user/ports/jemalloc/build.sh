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
mkdir -p "$out" "$work/obj"
cd "$work"
cp -R "$src/src" "$src/include" .
patch -s -p1 -i "$recipe/native.patch"
cp "$recipe/config.h" include/jemalloc/internal/jemalloc_internal_defs.h
sed -e "s/@install_suffix@//g" -e "s/@private_namespace@/je_/g" \
    include/jemalloc/internal/jemalloc_preamble.h.in >include/jemalloc/internal/jemalloc_preamble.h

# Only the allocator sources consume these declarations. Keep the upstream
# je_ prefix and generate no libc symbol aliases.
cat >include/jemalloc/jemalloc.h <<'HEADER'
#pragma once
#define JEMALLOC_HAVE_ATTR
#define JEMALLOC_HAVE_ATTR_ALLOC_SIZE
#define JEMALLOC_HAVE_ATTR_FORMAT_ARG
#define JEMALLOC_HAVE_ATTR_FORMAT_PRINTF
#define JEMALLOC_HAVE_ATTR_FALLTHROUGH
#define JEMALLOC_HAVE_ATTR_COLD
#define JEMALLOC_USABLE_SIZE_CONST
#define LG_SIZEOF_PTR 3
HEADER
sed -e 's/@jemalloc_version@/5.3.0/g' -e 's/@jemalloc_version_major@/5/g' \
    -e 's/@jemalloc_version_minor@/3/g' -e 's/@jemalloc_version_bugfix@/0/g' \
    -e 's/@jemalloc_version_nrev@/0/g' -e 's/@jemalloc_version_gid@/0/g' \
    -e 's/@je_@/je_/g' -e 's/@install_suffix@//g' \
    include/jemalloc/jemalloc_macros.h.in include/jemalloc/jemalloc_protos.h.in \
    include/jemalloc/jemalloc_typedefs.h.in >>include/jemalloc/jemalloc.h

for unit in src/*.c "$recipe/pages-aether.c"; do
    case "$unit" in
        src/pages.c|src/zone.c|src/prof_sys.c|src/prof_log.c) continue ;;
    esac
    pool_add "$sdk/bin/clang" -std=gnu11 -O2 -fPIC -fvisibility=hidden -femulated-tls \
        -ffunction-sections -fdata-sections -DJEMALLOC_NO_PRIVATE_NAMESPACE \
        -Iinclude -isystem "$sdk/include" -isystem "$sysroot/usr/include" \
        -c "$unit" -o "obj/${unit##*/}.o"
done
pool_drain
"$AETHER_LD" --gc-sections -shared -z defs -z now -z relro --hash-style=sysv \
    -soname libjemalloc.so -o "$out/libjemalloc.so" obj/*.o \
    -L"$sdk/lib" -L"$sysroot/usr/lib" -l:libaether-c.so.1 -l:libm.so.1 \
    -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
