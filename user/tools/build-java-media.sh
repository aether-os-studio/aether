#!/bin/sh
set -eu
tools=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
port="$tools/../ports/$1"
out=$DESTDIR/usr
mkdir -p "$out/lib" "$out/share/licenses/$1"
sh "$port/build.sh" "$AETHER_SOURCE" "$AETHER_SYSROOT" "$out/lib"
case "$1" in
    openal|jemalloc) cp "$AETHER_SOURCE/COPYING" "$out/share/licenses/$1/" ;;
    sdl3) cp "$AETHER_SOURCE/LICENSE.txt" "$out/share/licenses/$1/" ;;
esac
