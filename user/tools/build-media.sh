#!/bin/sh
# The host utilities produce sources only. Target objects use the bare ABI.
set -eu
tools_dir=$(cd "$(dirname "$0")" && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
package=$1
recipe=$tools_dir/../ports/$package
src=$AETHER_SOURCE
sdk=$AETHER_SYSROOT/usr
inc=$sdk/include
lib=$sdk/lib
out=$DESTDIR/usr
mkdir -p "$AETHER_BUILD" "$out/include" "$out/lib" "$out/share/licenses/$package"
cd "$AETHER_BUILD"
build=$PWD
resource=$("$AETHER_CC" -print-resource-dir)
flags=""
cxxbase=$inc
objects=""
runtime="-l:libport.so.1 -l:libdriver.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1 -lbuiltins"
compile() {
    case "$2" in
        *.cc|*.cpp|*.cxx)
            "$AETHER_CXX" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
                -std=c++17 -ffreestanding -fPIC -nostdinc -fno-stack-protector \
                -ffunction-sections -fdata-sections -fno-strict-aliasing -O2 \
                -fno-exceptions -femulated-tls -D__aether__=1 -DNDEBUG \
                $flags -I"$cxxbase/c++/v1" -I"$cxxbase/aether/cxx" \
                -I"$inc/aether/port" -I"$inc" \
                -isystem "$resource/include" "$@"
            return;;
    esac
    "$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
        -ffreestanding -fPIC -nostdinc -fno-stack-protector -fno-common \
        -ffunction-sections -fdata-sections -fno-strict-aliasing -O2 -g \
        -D__aether__=1 -Wno-macro-redefined -D_GNU_SOURCE=1 -std=gnu11 -Werror=implicit-function-declaration \
        $flags -I"$inc/aether/port" -I"$inc" -isystem "$resource/include" "$@"
}
sources() {
    for file do
        # Use the full relative path to avoid colliding plugin basenames.
        obj=${file#"$src"/}
        obj=${obj#"$recipe"/}
        obj=${obj#"$build"/}
        obj=obj/$package/$obj.o
        mkdir -p "$(dirname "$obj")"
        pool_add compile -c "$file" -o "$obj"
        objects="$objects $obj"
    done
}
shared() {
    pool_drain
    soname=$1
    shift
    "$AETHER_LD" -nostdlib -shared -z defs -z now -z relro --gc-sections \
        --hash-style=sysv -z max-page-size=4096 --build-id=none -soname "$soname" \
        -o "$out/lib/$soname" $objects -L"$out/lib" -L"$lib" --as-needed "$@" $runtime
    objects=""
}
program() {
    pool_drain
    name=$1
    shift
    mkdir -p "$out/bin"
    "$AETHER_LD" $AETHER_PIE_FLAGS -z defs -o "$out/bin/$name" \
        "$lib/port-start.o" "$lib/port-entry.o" $objects \
        -L"$out/lib" -L"$lib" --as-needed "$@" $runtime
    objects=""
}
license() {
    for file do
        cp "$src/$file" "$out/share/licenses/$package/"
    done
}
. "$recipe/build.sh"
pool_drain
