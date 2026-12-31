#!/bin/sh
# Build an upstream command against the opt-in Aether source port SDK.
set -eu
port=${1:?missing port}
tools_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
recipe="$root/user/ports/$port"
src=${AETHER_SOURCE:?missing upstream source}
build=${AETHER_BUILD:?missing build directory}
lib="${AETHER_SYSROOT:?missing sysroot}/usr/lib"
mkdir -p "$build/objects" "$DESTDIR/bin"
cd "$build"
flags="--target=$AETHER_BARE_TRIPLE $AETHER_BARE_CFLAGS -fPIC -ffreestanding -nostdinc -fno-stack-protector -fno-builtin -fno-common -ffunction-sections -fdata-sections -O2 -g -std=gnu11 -D__aether__=1"
includes="-I$lib/../include/aether/port -I$lib/../include -isystem $("$AETHER_CC" -print-resource-dir)/include"
export flags includes
compile() {
    "$AETHER_CC" $flags $includes "$@"
}
objects=""
compile_object() {
    object=$1
    shift
    objects="$objects $object"
    pool_add compile "$@" -o "$object"
}
link() {
    pool_drain
    "$AETHER_LD" $AETHER_PIE_FLAGS --as-needed \
        -o "$build/$port" \
        "$lib/port-start.o" "$lib/port-entry.o" $objects -L"$lib" \
        -l:libport.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
}
. "$recipe/build.sh"
install -Dm755 "$build/$port" "$DESTDIR/bin/$port"
install -Dm644 "$src/${license:-COPYING}" "$DESTDIR/usr/share/licenses/$port/COPYING"
