#!/bin/sh
set -eu

: "${AETHER_SOURCE:?AETHER_SOURCE must name the NVIDIA installer source}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_NVIDIA_SOURCE:?AETHER_NVIDIA_SOURCE must name the NVIDIA kernel module source}"
: "${DESTDIR:?DESTDIR must be set}"

version=$(sed -n 's/^NVIDIA_VERSION[[:space:]]*=[[:space:]]*//p' "$AETHER_NVIDIA_SOURCE/version.mk")
test -n "$version"
mkdir -p "$AETHER_BUILD"
AETHER_BUILD=$(cd "$AETHER_BUILD" && pwd)
rm -rf "$AETHER_BUILD/extracted"
sh "$AETHER_SOURCE/driver.run" --extract-only --target "$AETHER_BUILD/extracted"
directory="$DESTDIR/lib/firmware/nvidia/$version"
mkdir -p "$directory" "$DESTDIR/usr/share/licenses/nvidia-firmware"
largest_pair=0
for family in tu10x ga10x; do
    pair=0
    for kind in gsp ucodes; do
        image=$AETHER_BUILD/extracted/firmware/${kind}_$family.bin
        cp "$image" "$directory/"
        bytes=$(wc -c < "$image")
        pair=$((pair + bytes))
    done
    if [ "$pair" -gt "$largest_pair" ]; then
        largest_pair=$pair
    fi
done
# RM holds both files while kgspCreateRadix3 copies their payloads into
# DMA memory. The chip family is identified only after LKL has booted.
include=$DESTDIR/usr/lib/lcompat/nvidia-open/include/lcompat
mkdir -p "$include"
printf '#define NVIDIA_FIRMWARE_WORKING_SET %sUL\n' "$((2 * largest_pair))" \
    > "$include/nvidia-firmware-size.h"
cp "$AETHER_BUILD/extracted/LICENSE" "$DESTDIR/usr/share/licenses/nvidia-firmware/"
