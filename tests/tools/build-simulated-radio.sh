#!/bin/sh
# Use the production architecture port and headers; only the test executable
# links this kernel object with mac80211's simulated radio enabled.
set -eu
sysroot=$1
out=$2
arch=$3
build=$(dirname "$sysroot")/pkg-builds/aether-rtw88-runtime
tree=$build/linux
mkdir -p "$out"
if ! cmp -s "$build/objects/.config" "$out/.sdk-config"; then
    cp "$build/objects/.config" "$out/.config"
    "$tree/scripts/config" --file "$out/.config" --enable MAC80211_HWSIM
    cp "$build/objects/.config" "$out/.sdk-config"
fi
if [ "$(gcc -dumpmachine | cut -d- -f1)" != "$arch" ]; then
    export CROSS_COMPILE="$arch-unknown-linux-gnu-"
fi
export ARCH=lkl
export PKG_CONFIG_PATH="${AETHER_HOST_PKG_CONFIG_PATH:-${PKG_CONFIG_PATH:-}}"
make -s -C "$tree" O="$out" olddefconfig
make -s -C "$tree" O="$out" -j"${AETHER_BUILD_JOBS:-$(nproc)}" lkl-library
