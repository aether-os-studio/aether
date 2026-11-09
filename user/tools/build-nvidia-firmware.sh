#!/bin/sh
set -eu

: "${AETHER_SOURCE:?AETHER_SOURCE must name the NVIDIA installer source}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_NVIDIA_SDK:?AETHER_NVIDIA_SDK must name the RM headers}"
: "${DESTDIR:?DESTDIR must be set}"

version=$(sed -n 's/^#define AETHER_NVIDIA_VERSION "\([0-9.]*\)"$/\1/p' "$AETHER_NVIDIA_SDK/version.h")
test -n "$version"
mkdir -p "$AETHER_BUILD"
AETHER_BUILD=$(cd "$AETHER_BUILD" && pwd)
rm -rf "$AETHER_BUILD/extracted"
sh "$AETHER_SOURCE/driver.run" --extract-only --target "$AETHER_BUILD/extracted"
directory="$DESTDIR/lib/firmware/nvidia/$version"
mkdir -p "$directory" "$DESTDIR/usr/share/licenses/nvidia-firmware"
for file in gsp_tu10x gsp_ga10x ucodes_tu10x ucodes_ga10x; do
    cp "$AETHER_BUILD/extracted/firmware/$file.bin" "$directory/"
done
cp "$AETHER_BUILD/extracted/LICENSE" "$DESTDIR/usr/share/licenses/nvidia-firmware/"
