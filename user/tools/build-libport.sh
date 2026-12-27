#!/bin/sh
# Freestanding source compatibility for ported commands.
set -eu
tools_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
src="$root/sys/libport"
mkdir -p "$AETHER_BUILD" "$DESTDIR/usr/lib" "$DESTDIR/usr/include/aether/port"
cd "$AETHER_BUILD"
compile() {
    "$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
        -fPIC -ffreestanding -nostdinc -fno-stack-protector -fno-builtin \
        -ffunction-sections -fdata-sections -fno-common -O2 -g -std=gnu11 \
        -Wall -Wextra -Werror -D__aether__=1 -I"$src/include" \
        -I"$root/sys/include" -I"$root/sys/libnative/include" \
        -I"$root/sys/libdevice/include" -isystem "$("$AETHER_CC" -print-resource-dir)/include" "$@"
}
objects="jump.o"
for file in "$src/"*.c; do
    [ "$file" != "$src/entry.c" ] || continue
    objects="$objects ${file##*/}.o"
    pool_add compile -c "$file" -o "${file##*/}.o"
done
case "$AETHER_ARCH" in
    riscv*) cpu=riscv ;;
    *) cpu=$AETHER_ARCH ;;
esac
compile -c "$src/arch/$cpu/jump.S" -o jump.o
pool_drain
"$AETHER_LD" -nostdlib -shared -z defs -z now -z relro --hash-style=sysv \
    -z max-page-size=4096 --build-id=none -soname libport.so.1 \
    -o "$DESTDIR/usr/lib/libport.so.1" $objects -L"$AETHER_SYSROOT/usr/lib" \
    -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
compile -c "$src/entry.c" -o "$DESTDIR/usr/lib/port-entry.o"
cp -R "$src/include/." "$DESTDIR/usr/include/aether/port/"
compile -c "$root/sys/libsys/arch/$AETHER_ARCH/start.S" -o "$DESTDIR/usr/lib/port-start.o"
