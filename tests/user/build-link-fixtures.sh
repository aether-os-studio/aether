#!/bin/sh
set -eu

AETHER_ARCH=$1
output=$2
sysroot=$3
. user/tools/toolchain.sh "$AETHER_ARCH"

build_library() {
    name=$1
    source=$2
    shift 2
    "$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
        -std=c11 -ffreestanding -fno-stack-protector -fPIC -Isys/include \
        -c "$source" -o "$output/$name.o"
    "$AETHER_LD" -nostdlib -shared -z now -z relro --hash-style=sysv \
        -z max-page-size=4096 -soname "$name.so.1" -o "$output/$name.so.1" \
        "$output/$name.o" "$@"
}

build_library liblink-dependency tests/user/native-link-dependency.c
build_library liblink-guest tests/user/native-link-library.c \
    "$output/liblink-dependency.so.1" "$sysroot/usr/lib/libsys.so.1"
