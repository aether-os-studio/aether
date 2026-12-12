#!/bin/sh
# Build the driver's Kconfig dependency closure without the LKL distro defconfig.
set -eu
tree=$1
out=$2
shift 2
if [ "${AETHER_ARCH:-$(uname -m)}" != riscv32 ]; then
    set -- 64BIT "$@"
fi
set -- EXPERT PRINTK PRINTK_TIME BUG KALLSYMS HIGH_RES_TIMERS MULTIUSER SYSFS \
       "${AETHER_LKL_OPTIMIZE:-CC_OPTIMIZE_FOR_SIZE}" "$@"
mkdir -p "$out"
fragment=$(cd "$out" && pwd)/driver.config
printf 'CONFIG_%s=y\n' "$@" > "$fragment"
KCONFIG_ALLCONFIG="$fragment" make -s -C "$tree" O="$out" ARCH=lkl allnoconfig
for symbol do
    grep -qx "CONFIG_${symbol}=y" "$out/.config" || {
        echo "LKL Kconfig could not enable $symbol" >&2
        exit 1
    }
done
