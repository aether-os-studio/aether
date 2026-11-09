#!/bin/sh
set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
: "${AETHER_SOURCE:?AETHER_SOURCE must name the NVIDIA source}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${DESTDIR:?DESTDIR must be set}"

if [ "$AETHER_ARCH" != x86_64 ]; then
    echo "nvidia-open: the native RM/KMS port requires x86_64" >&2
    exit 1
fi
mkdir -p "$AETHER_BUILD"
AETHER_BUILD="$(cd "$AETHER_BUILD" && pwd)"
for part in nvidia nvidia-modeset; do
    make -C "$AETHER_SOURCE/src/$part" -f "$root/drivers/gpu/nvidia-open/upstream.mk" \
        -j"$AETHER_BUILD_JOBS" all \
        OUTPUTDIR="$AETHER_BUILD/$part" \
        OUTPUTDIR_ABSOLUTE="$AETHER_BUILD/$part" \
        TARGET_ARCH=x86_64 TARGET_OS=Linux \
        CC="$AETHER_CC" CXX="$AETHER_CXX" LD="$AETHER_LD" \
        OBJCOPY="$AETHER_OBJCOPY" STRIP="$AETHER_STRIP" CONDITIONAL_CFLAGS=
done

mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/nvidia-open"
"$AETHER_AR" rcs "$DESTDIR/usr/lib/libnvidia-open-rm.a" \
    "$AETHER_BUILD/nvidia/nv-kernel.o"
# Both upstream modules define this helper; KMS calls its own copy.
mkdir -p "$AETHER_BUILD/nvidia-modeset/native"
"$AETHER_OBJCOPY" --localize-symbol=nvstatusToString \
    "$AETHER_BUILD/nvidia-modeset/nv-modeset-kernel.o" \
    "$AETHER_BUILD/nvidia-modeset/native/nv-modeset-kernel.o"
"$AETHER_AR" rcs "$DESTDIR/usr/lib/libnvidia-open-modeset.a" \
    "$AETHER_BUILD/nvidia-modeset/native/nv-modeset-kernel.o"
headers="$(cd "$DESTDIR/usr/include/nvidia-open" && pwd)"
(
    cd "$AETHER_SOURCE"
    find src kernel-open/common/inc -type f -name '*.h' \
        -exec cp --parents -t "$headers" {} +
)
licenses="$DESTDIR/usr/share/licenses/open-gpu-kernel-modules"
mkdir -p "$licenses"
cp "$AETHER_SOURCE/COPYING" "$licenses/"
cp "$AETHER_SOURCE/version.mk" "$DESTDIR/usr/include/nvidia-open/"
version=$(sed -n 's/^NVIDIA_VERSION[[:space:]]*=[[:space:]]*//p' "$AETHER_SOURCE/version.mk")
test -n "$version"
printf '#define AETHER_NVIDIA_VERSION "%s"\n' "$version" >"$headers/version.h"
