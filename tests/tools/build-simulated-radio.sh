#!/bin/sh
# Use the production architecture port and headers; only the test executable
# links this kernel object with simulated radio and TAP devices enabled.
set -eu
sysroot=$1
out=$2
arch=$3
build=$(dirname "$sysroot")/pkg-builds/aether-rtw88-runtime
tree=$build/linux
mkdir -p "$out"
exec 9>"$out/.build.lock"
flock 9
if [ "$(gcc -dumpmachine | cut -d- -f1)" != "$arch" ]; then
    export CROSS_COMPILE="$arch-unknown-linux-gnu-"
fi
export ARCH=lkl
export PKG_CONFIG_PATH="${AETHER_HOST_PKG_CONFIG_PATH:-${PKG_CONFIG_PATH:-}}"
fragment="$out/driver.config"
{
    cat "$build/objects/driver.config"
    printf '%s\n' CONFIG_MAC80211_HWSIM=y CONFIG_NET_CORE=y CONFIG_TUN=y
} > "$fragment.tmp"
if ! cmp -s "$fragment.tmp" "$fragment" || [ ! -f "$out/.config" ]; then
    mv "$fragment.tmp" "$fragment"
    KCONFIG_ALLCONFIG="$fragment" make -s -C "$tree" O="$out" allnoconfig
else
    rm "$fragment.tmp"
fi
make -s -C "$tree" O="$out" -j"${AETHER_BUILD_JOBS:-$(nproc)}" lkl-library
