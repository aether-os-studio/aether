#!/bin/sh
set -eu
tree=$1
out=$2
build=$AETHER_BUILD
source=${AETHER_NVIDIA_SOURCE:?missing NVIDIA source}
nv=$build/kernel-open
objects=$build/nvidia-objects
modules='nvidia nvidia-modeset nvidia-drm nvidia-uvm'
jobs=$AETHER_BUILD_JOBS
cc=${CROSS_COMPILE:-}gcc
ld=${CROSS_COMPILE:-}ld.bfd
nm=${CROSS_COMPILE:-}nm
objcopy=${CROSS_COMPILE:-}objcopy

# NVIDIA probes GPL and non-GPL exports, even for built-in drivers.
make -s -C "$tree" O="$out" ARCH=lkl -j"$jobs" vmlinux
(cd "$out" && scripts/mod/modpost -M -o Module.symvers vmlinux.o)
mkdir -p "$nv" "$objects"
cp -a "$source/kernel-open/." "$nv/"
for part in nvidia nvidia-modeset; do
    bin=nv-kernel
    test "$part" = nvidia || bin=nv-modeset-kernel
    dir=$build/$part-core
    make -C "$source/src/$part" -j"$jobs" TARGET_ARCH=x86_64 TARGET_OS=Linux \
        OUTPUTDIR="$dir" OUTPUTDIR_ABSOLUTE="$dir" CC="$cc -D__aether__" \
        CXX="${CROSS_COMPILE:-}g++" LD="$ld" AR="${CROSS_COMPILE:-}ar" \
        OBJCOPY="$objcopy" STRIP="${CROSS_COMPILE:-}strip" NM="$nm"
    ln -sf "$dir/$bin.o" "$nv/$part/$bin.o_binary"
done

# Kbuild supplies each module name and order. Compile module_init as an
# initcall so the normal Linux boot sequence initializes the four components.
make -C "$tree" O="$out" M="$nv" MO="$objects" ARCH=lkl -j"$jobs" \
    NV_KERNEL_SOURCES="$tree" NV_KERNEL_OUTPUT="$out" NV_SPECTRE_V2=0 \
    NV_KERNEL_MODULES="$modules" 'CFLAGS_MODULE=-include asm/nvidia-init.h -UMODULE -DKBUILD_MODFILE=KBUILD_MODNAME' \
    nvidia.o nvidia-modeset.o nvidia-drm.o nvidia-uvm.o
for part in $modules; do
    "$nm" "$objects/$part.o" | awk '
        NF == 3 && $3 ~ /^__export_symbol_/ { sub(/^__export_symbol_/, "", $3); keep[$3]=1; next }
        NF == 3 && $2 ~ /^[A-Z]$/ { defined[$3]=1 }
        END { for (s in defined) if (!(s in keep)) print s }
    ' > "$objects/$part.local"
    "$objcopy" --localize-symbols="$objects/$part.local" \
        "$objects/$part.o" "$tree/arch/lkl/drivers/$part.o_shipped"
done
