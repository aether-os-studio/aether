#!/bin/sh
set -eu

tools=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
. "$tools/toolchain.sh" "$AETHER_ARCH"
ports=$(realpath "$tools/../ports")
build=$AETHER_BUILD
sysroot=$AETHER_SYSROOT
boot=${BOOT_JDK:-$(dirname "$(dirname "$(realpath "$(command -v javac)")")")}
unset MAKEFLAGS MFLAGS MAKELEVEL MAKEOVERRIDES
mkdir -p "$build" "$DESTDIR/usr/lib"

# Compile the math and foreign-call sources with the native SDK's headers.
support_library() (
    recipe=$ports/$1
    src=$2
    out=$3
    mkdir -p "$build/$1" "$out/include" "$out/lib" "$out/share/licenses/$1"
    cd "$build/$1"
    objects=
    sources() {
        for unit do
            [ -f "$unit" ] || continue
            obj=${unit##*/}.o
            pool_add "$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
                -ffreestanding -fPIC -fno-stack-protector -O2 -std=gnu11 -D__aether__=1 \
                $flags -isystem "$sdk/include" -isystem "$sysroot/usr/include" \
                -c "$unit" -o "$obj"
            objects="$objects $obj"
        done
    }
    shared() {
        pool_drain
        "$AETHER_LD" -shared -z defs -z now -z relro --hash-style=sysv -soname "$1" \
            -o "$out/lib/$1" $objects -L"$sysroot/usr/lib" -lbuiltins
    }
    license() { cp "$src/$1" "$out/share/licenses/$package/"; }
    package=$1
    . "$recipe/$4"
)

case "$1" in
openjdk25)
    port=$ports/openjdk25
    sdk=$build/sdk
    sh "$port/prepare-sdk.sh" "$AETHER_MUSL" "$AETHER_LIBCXX" "$sdk"
    support_library musl "$AETHER_MUSL" "$sdk" math.sh
    sh "$port/build-sdk-runtime.sh" "$AETHER_MUSL" "$AETHER_LIBCXX" "$sysroot" "$sdk"
    if [ ! -d "$build/source" ]; then
        sh "$port/prepare.sh" "$AETHER_SOURCE/jdk.tar.gz" "$build/source"
    fi
    sh "$port/configure.sh" "$build/source" "$boot" "$sysroot" "$sdk" --with-source-date=version
    make -C "$build/source" CONF=aether-native JOBS="$AETHER_BUILD_JOBS" images
    mkdir -p "$DESTDIR/usr/lib/jdk"
    cp -R "$build/source/build/aether-native/images/jdk/." "$DESTDIR/usr/lib/jdk/"
    mkdir -p "$DESTDIR/usr/lib/jdk-sdk"
    cp -R "$sdk/include" "$sdk/bin" "$sdk/lib" "$sdk/share" "$DESTDIR/usr/lib/jdk-sdk/"
    ;;
jna)
    sdk=$sysroot/usr/lib/jdk-sdk
    support_library libffi "$AETHER_LIBFFI" "$build/ffi" build.sh
    export JAVAC="$boot/bin/javac"
    sh "$ports/jna/build.sh" "$AETHER_SOURCE" "$AETHER_SOURCE/dist/jna.jar" \
        "$sysroot/usr/lib/jdk" "$sdk" "$build/ffi" "$sysroot" "$DESTDIR/usr/lib"
    mkdir -p "$DESTDIR/usr/share/licenses/jna"
    cp "$AETHER_SOURCE/LICENSE" "$DESTDIR/usr/share/licenses/jna/"
    cp "$build/ffi/share/licenses/libffi/LICENSE" "$DESTDIR/usr/share/licenses/jna/libffi.txt"
    ;;
lwjgl)
    sdk=$sysroot/usr/lib/jdk-sdk
    support_library libffi "$AETHER_LIBFFI" "$build/ffi" build.sh
    export JAVAC="$boot/bin/javac" JAR="$boot/bin/jar"
    sh "$ports/lwjgl/build.sh" "$AETHER_SOURCE" "$AETHER_JSPECIFY" \
        "$sysroot/usr/lib/jdk" "$sdk" "$sysroot" "$build/ffi" "$AETHER_FREETYPE" "$DESTDIR/usr"
    ;;
*)
    echo "Unknown Java package: $1" >&2
    exit 2
    ;;
esac
