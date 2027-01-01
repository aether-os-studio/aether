#!/bin/sh
set -eu

if [ "$#" -ne 7 ]; then
    echo "usage: sh $0 <jna-source> <jna-jar> <target-jdk> <aether-sdk> <libffi> <aether-sysroot> <output-directory>" >&2
    exit 2
fi

source=$(realpath "$1")
jar=$(realpath "$2")
jdk=$(realpath "$3")
sdk=$(realpath "$4")
ffi=$(realpath "$5")
sysroot=$(realpath "$6")
output=$(realpath -m "$7")
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM

mkdir -p "$work/native" "$work/headers" "$work/classes" "$output"
cp "$source/native/dispatch.c" "$source/native/dispatch.h" \
    "$source/native/callback.c" "$source/native/protect.h" "$work/native/"
patch --batch -d "$work" -p1 -i "$recipe/patches/0001-use-aether-library-and-thread-abi.patch"

"${JAVAC:-javac}" -cp "$jar" -h "$work/headers" -d "$work/classes" \
    "$source/src/com/sun/jna/Function.java" "$source/src/com/sun/jna/Native.java"

for unit in dispatch callback; do
    "$sdk/bin/clang" -std=gnu11 -O2 -fPIC -femulated-tls -D__aether__=1 \
        -DNDEBUG -DNO_JAWT=1 -DJNA_JNI_VERSION='"7.0.4"' \
        -I"$ffi/include" -I"$work/headers" -I"$jdk/include" -I"$jdk/include/aether" \
        -isystem "$sdk/include" -isystem "$sysroot/usr/include" \
        -c "$work/native/$unit.c" -o "$work/$unit.o"
done

ld.lld -shared -z defs -z now -z relro --hash-style=sysv -soname libjnidispatch.so \
    -o "$work/libjnidispatch.so" "$work/dispatch.o" "$work/callback.o" \
    "$ffi/lib/libffi-call.a" -L"$sdk/lib" -L"$sysroot/usr/lib" \
    -l:libaether-c.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
install -m755 "$work/libjnidispatch.so" "$output/libjnidispatch.so"
