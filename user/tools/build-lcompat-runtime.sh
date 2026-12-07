#!/bin/sh
set -eu
tools_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$tools_dir/../.." && pwd)
port=$repo/drivers/${1:?expected driver directory}
family=${port##*/}
bus=${2:?expected Aether bus adapter}
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
backend=$repo/drivers/lcompat/lkl
tree=$AETHER_BUILD/linux
out=$AETHER_BUILD/objects
mkdir -p "$AETHER_BUILD" "$out"

# A private copy keeps architecture patches out of the shared headers and
# the pristine upstream driver sources. Only reuse a fully prepared tree.
set -- "$AETHER_OVERLAY" "$backend/prepare.sh" "$backend/linux-7.3.patch"
if [ "$bus" = pci ]; then
    set -- "$@" "$backend/gpu.patch"
fi
if [ -f "$port/lkl.patch" ]; then
    set -- "$@" "$port/lkl.patch"
fi
signature=$( (echo "$AETHER_SOURCE"; sha256sum "$@"
    if [ "$bus" = pci ]; then
        (cd "$backend/gpu" && find . -type f -print0 | sort -z | xargs -0 sha256sum)
    fi
    if [ -d "$port/linux" ]; then
        (cd "$port/linux" && find . -type f -print0 | sort -z | xargs -0 sha256sum)
    fi
) | sha256sum)
if [ ! -f "$tree/.aether-overlay" ] || [ "$(cat "$tree/.aether-overlay")" != "$signature" ]; then
    scratch=$(mktemp -d "$AETHER_BUILD/source.XXXXXXXX")
    trap 'rm -rf "$scratch"' EXIT
    sh "$backend/prepare.sh" "$AETHER_SOURCE" "$AETHER_OVERLAY" "$scratch"
    if [ "$bus" = pci ]; then
        patch --batch -d "$scratch" -p1 < "$backend/gpu.patch"
        cp -R "$backend/gpu/." "$scratch/"
    fi
    if [ -f "$port/lkl.patch" ]; then
        patch --batch -d "$scratch" -p1 < "$port/lkl.patch"
    fi
    if [ -d "$port/linux" ]; then
        cp -R "$port/linux/." "$scratch/"
    fi
    echo "$signature" > "$scratch/.aether-overlay"
    rm -rf "$tree"
    mv "$scratch" "$tree"
fi

if [ "$(gcc -dumpmachine | cut -d- -f1)" != "$AETHER_ARCH" ]; then
    export CROSS_COMPILE="$AETHER_TRIPLE-"
fi
export ARCH=lkl
unset PKG_CONFIG_SYSROOT_DIR PKG_CONFIG_LIBDIR
export PKG_CONFIG_PATH="${AETHER_HOST_PKG_CONFIG_PATH:-${PKG_CONFIG_PATH:-}}"
sh "$port/configure.sh" "$tree" "$out"
if [ -f "$port/kernel.sh" ]; then
    sh "$port/kernel.sh" "$tree" "$out"
    export AETHER_NVIDIA_BUILTIN=y
fi
make -C "$tree" O="$out" ARCH=lkl -j"$AETHER_BUILD_JOBS" lkl-library scripts_unifdef

sdk=$DESTDIR/usr/lib/lcompat/$family
mkdir -p "$sdk"
include=$sdk/include
(
    cd "$out"
    srctree="$tree" objtree="$out" python3 "$tree/arch/lkl/scripts/headers_install.py" \
        -j"$AETHER_BUILD_JOBS" "$include"
)
cp "$tree/tools/lkl/include/lkl.h" "$tree/tools/lkl/include/lkl_host.h" "$include/"
# The SDK uses the sysroot's struct iovec declaration. Host operations below
# are implemented by Aether and do not link the upstream POSIX backend.
printf '%s\n' '#define LKL_HOST_CONFIG_POSIX 1' > "$include/lkl_autoconf.h"
mkdir -p "$include/lcompat"
install -m644 "$backend/native.h" "$include/lcompat/native.h"
install -m644 "$backend/host-thread.h" "$include/lcompat/host-thread.h"

native_flags="$AETHER_SYSTEM_CFLAGS -O2 -ffreestanding -fno-builtin -fno-stack-protector -fPIC -ffunction-sections -fdata-sections"
native_headers="-I$repo/sys/include -I$repo/sys/libnative/include -I$repo/sys/libdriver/include -I$repo/drivers/usb/include"
host_flags=
if [ "$bus" = pci ]; then
    host_flags=-DLCOMPAT_HOST_MMU_EXTENSIONS
fi
host_arch=$AETHER_ARCH
case "$host_arch" in
    riscv32 | riscv64) host_arch=riscv ;;
esac
host_objects=
for part in host host-sync host-thread "arch/$host_arch/jump"; do
    source=$backend/$part.c
    if [ ! -f "$source" ]; then
        source=$backend/$part.S
    fi
    object=$out/${part##*/}.host.o
    "$AETHER_CC" --target="$AETHER_TRIPLE" --sysroot="$AETHER_SYSROOT" \
        $native_flags $native_headers $host_flags -Wall -Wextra -Werror -isystem "$include" \
        -c "$source" -o "$object"
    host_objects="$host_objects $object"
done
for part in iomem fs; do
    object=$out/$part.host.o
    "$AETHER_CC" --target="$AETHER_TRIPLE" --sysroot="$AETHER_SYSROOT" \
        $native_flags -include stdint.h -include stddef.h -isystem "$include" \
        -c "$tree/tools/lkl/lib/$part.c" -o "$object"
    host_objects="$host_objects $object"
done
"$AETHER_LD" -r --gc-sections -u lkl_host_ops -u lkl_printf -u lkl_bug \
    -u aether_lkl_thread_init -u aether_lkl_thread_context \
    -u aether_lkl_thread_set_context \
    -u lkl_opendir -u lkl_readdir -u lkl_errdir -u lkl_closedir \
    -o "$out/lkl-host.o" $host_objects
adapters=
while IFS= read -r part; do
    [ -n "$part" ] || continue
    object=$out/$part.adapter.o
    src=$backend
    set --
    if [ -f "$port/$part.c" ]; then
        src=$port
        set -- -I"$include/lcompat"
        if [ -n "${AETHER_NVIDIA_SOURCE:-}" ]; then
            set -- "$@" -I"$AETHER_NVIDIA_SOURCE/kernel-open/common/inc" \
                -I"$AETHER_NVIDIA_SOURCE/kernel-open/nvidia-drm"
        fi
    fi
    "$AETHER_CC" --target="$AETHER_TRIPLE" --sysroot="$AETHER_SYSROOT" \
        $native_flags $native_headers -Wall -Wextra -Werror -I"$repo/drivers/libcdev/include" -isystem "$include" \
        "$@" -I"$sdk/include" -c "$src/$part.c" -o "$object"
    install -Dm644 "$src/$part.h" "$include/lcompat/$part.h"
    adapters="$adapters $object"
done <<ADAPTERS
native
$(cat "$port/adapters.list")
ADAPTERS
rm -f "$DESTDIR/usr/lib/liblcompat-$family.a"
"$AETHER_AR" rcs "$DESTDIR/usr/lib/liblcompat-$family.a" "$out/lkl.o" "$out/lkl-host.o" $adapters
if [ "$family" = nvidia-open ]; then
    install -Dm644 "$AETHER_NVIDIA_SOURCE/COPYING" "$DESTDIR/usr/share/licenses/aether-nvidia-open-runtime/COPYING"
fi
python3 "$backend/modinfo.py" "$out/modules.builtin.modinfo" "$family" "$sdk" --bus "$bus"
install -Dm644 "$tree/LICENSES/preferred/GPL-2.0" "$DESTDIR/usr/share/licenses/aether-$family-runtime/GPL-2.0"
