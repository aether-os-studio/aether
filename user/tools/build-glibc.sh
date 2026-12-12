#!/bin/sh
# Configure, build and install the ported glibc into the collected tree.
#

set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"

# shellcheck source=toolchain.sh
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
aether_require_builtins

: "${AETHER_SOURCE:?AETHER_SOURCE must be set}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_SYSROOT:?AETHER_SYSROOT must be set}"
: "${DESTDIR:?DESTDIR must be set}"

ports_dir="$tools_dir/../ports/glibc"
repo_root="$tools_dir/../.."

# The port is laid over the checkout here rather than carried in a patch, for
# the reason the mlibc port states: a patch is a snapshot, and a snapshot of
cp "$ports_dir/scripts/config.sub" "$AETHER_SOURCE/scripts/config.sub"
chmod +x "$AETHER_SOURCE/scripts/config.sub"
cp "$ports_dir/abi-tags" "$AETHER_SOURCE/abi-tags"

rm -rf "$AETHER_SOURCE/sysdeps/aether"
cp -R "$ports_dir/sysdeps/aether" "$AETHER_SOURCE/sysdeps/aether"
chmod +x "$AETHER_SOURCE/sysdeps/aether/preconfigure"

# The kernel's and the drivers' interface headers, under the name every source
# in the port includes them by -- and, in the kernel's case, in the place the
mkdir -p "$AETHER_SOURCE/sysdeps/aether/include/aether"
cp -R "$repo_root/sys/include/aether/." \
	"$AETHER_SOURCE/sysdeps/aether/include/aether/"
if [ -d "$repo_root/sys/libdriver/include/aether" ]; then
	cp -R "$repo_root/sys/libdriver/include/aether/." \
		"$AETHER_SOURCE/sysdeps/aether/include/aether/"
fi

# The native libraries the entry points are written against: the syscall
# wrappers, the posix client and their dependencies. They are compiled into
for name in syscall.c ipc.c interrupt.c exec.c entry.c archive.c device.c \
	image.c stack.c process.c; do
	cp "$repo_root/sys/libsys/$name" \
		"$AETHER_SOURCE/sysdeps/aether/libsys-$name"
done
cp "$repo_root/sys/libposix/client.c" \
	"$AETHER_SOURCE/sysdeps/aether/libsys-posix-client.c"

# The driver libraries the posix client and the card library reach through:
# `client.c` calls `ambus_resolve`, resolving walks the bus and its addresses,
for name in ambus.c resolve.c display.c cdev.c; do
	cp "$repo_root/sys/libdriver/$name" \
		"$AETHER_SOURCE/sysdeps/aether/libdriver-$name"
done

# DRM's userspace implementation is shared with native clients. Copy it from
# its canonical source so fixes to resource allocation and ioctls reach libc.
for name in card.c drmdrv.c drmioctl.c; do
    cp "$repo_root/drivers/gpu/libdrmdrv/$name" \
        "$AETHER_SOURCE/sysdeps/aether/libdrmdrv-$name"
done
for name in drmdrv.h drmioctl.h; do
    cp "$repo_root/drivers/gpu/libdrmdrv/include/$name" \
        "$AETHER_SOURCE/sysdeps/aether/include/$name"
done

# Native containers and their allocator also back the DRM resource indexes.
cp -R "$repo_root/sys/libnative/include/aether/." \
    "$AETHER_SOURCE/sysdeps/aether/include/aether/"
for name in hashmap.c umalloc.c lock.c; do
    cp "$repo_root/sys/libnative/$name" \
        "$AETHER_SOURCE/sysdeps/aether/libnative-$name"
done

for header in bits/types/stack_t.h bits/ss_flags.h; do
    cp "$AETHER_SOURCE/sysdeps/unix/sysv/linux/$header" \
        "$AETHER_SOURCE/sysdeps/aether/$header"
done

# Native entry conventions and syscall instructions are selected by sysdeps.
# Keep the copied routine names independent of the selected architecture.
case "$AETHER_ARCH" in
    x86_64)
        machine_sysdeps=x86_64
        mkdir -p "$AETHER_SOURCE/sysdeps/aether/x86_64/sys"
        cp "$AETHER_SOURCE/sysdeps/unix/sysv/linux/x86/sys/ucontext.h" \
            "$AETHER_SOURCE/sysdeps/aether/x86_64/sys/ucontext.h"
        ;;
    riscv32 | riscv64)
        machine_sysdeps=riscv
        mkdir -p "$AETHER_SOURCE/sysdeps/aether/riscv/sys"
        for header in ucontext.h hwprobe.h cachectl.h; do
            cp "$AETHER_SOURCE/sysdeps/unix/sysv/linux/riscv/sys/$header" \
                "$AETHER_SOURCE/sysdeps/aether/riscv/sys/$header"
        done
        ;;
    aarch64)
        machine_sysdeps=aarch64
        # Linux's arm64 directory is off the search path; take the headers and
        # the CPU feature probe the machine directory expects from it.
        linux_aarch64="$AETHER_SOURCE/sysdeps/unix/sysv/linux/aarch64"
        mkdir -p "$AETHER_SOURCE/sysdeps/aether/aarch64/sys" \
            "$AETHER_SOURCE/sysdeps/aether/aarch64/bits"
        for header in sys/ucontext.h sys/user.h bits/hwcap.h bits/procfs.h; do
            cp "$linux_aarch64/$header" \
                "$AETHER_SOURCE/sysdeps/aether/aarch64/$header"
        done
        # ucontext.h takes its register types from Linux's generic procfs.h.
        for header in sys/procfs.h bits/procfs-id.h bits/procfs-prregset.h \
            bits/procfs-extra.h; do
            cp "$linux_aarch64/../$header" \
                "$AETHER_SOURCE/sysdeps/aether/aarch64/$header"
        done
        for file in cpu-features.c dl-procinfo.c dl-procruntime.c; do
            cp "$linux_aarch64/$file" "$AETHER_SOURCE/sysdeps/aether/aarch64/$file"
        done
        ;;
esac
mkdir -p "$AETHER_SOURCE/sysdeps/aether/$machine_sysdeps"
for file in syscall.S thread.c image.c; do
    cp "$repo_root/sys/libsys/arch/$AETHER_ARCH/$file" \
        "$AETHER_SOURCE/sysdeps/aether/$machine_sysdeps/libsys-machine-$file"
done

# RV32's core has no lock-free 64-bit atomics and glibc calls none in, so the
# runtime's own lock-based stand-ins are machine routines of that port alone.
if [ -f "$repo_root/sys/libsys/arch/$AETHER_ARCH/atomics.c" ]; then
    cp "$repo_root/sys/libsys/arch/$AETHER_ARCH/atomics.c" \
        "$AETHER_SOURCE/sysdeps/aether/$machine_sysdeps/libsys-machine-atomics.c"
fi

# The kernel's headers, and only those.
#
kernel_include="$AETHER_BUILD/kernel-include"
rm -rf "$kernel_include"
mkdir -p "$kernel_include"
for name in asm asm-generic cxl drm fwctl linux misc mtd rdma regulator scsi \
	sound video xen; do
	if [ -d "$AETHER_SYSROOT/usr/include/$name" ]; then
		ln -s "$AETHER_SYSROOT/usr/include/$name" "$kernel_include/$name"
	fi
done

# What the compiler is told, in three parts.
#
builtin_include="$("$AETHER_CC" --target="$AETHER_TRIPLE" \
	-print-resource-dir)/include"
host_undefs="$("$AETHER_CC" --target="$AETHER_TRIPLE" -dM -E -x c /dev/null |
	sed -n 's/^#define \(__[a-z_]*linux[a-z_]*\|linux\) .*/-U\1/p' |
	tr '\n' ' ')"

cc="$AETHER_CC --target=$AETHER_TRIPLE -fuse-ld=lld -Wno-unused-command-line-argument --sysroot=$AETHER_SYSROOT -nostdinc \
-isystem $kernel_include -isystem $builtin_include $host_undefs"
cxx="$AETHER_CXX --target=$AETHER_TRIPLE -fuse-ld=lld -Wno-unused-command-line-argument --sysroot=$AETHER_SYSROOT --stdlib=libc++ \
-nostdinc -isystem $kernel_include -isystem $builtin_include $host_undefs"

# Two more flags, both naming the compiler's own crt directory, and there are
# two of them because `-B` is not `-L`.
build_cc="$cc -B$AETHER_CRT_DIR -L$AETHER_CRT_DIR"

# The nix shell puts its own `-rpath` in `NIX_LDFLAGS`, and `$AETHER_CC` is a
# nix wrapper, so every link in this build picks it up -- including the loader's
NIX_LDFLAGS="$(printf '%s\n' "${NIX_LDFLAGS:-}" | sed 's/-rpath [^ ]*//g')"
export NIX_LDFLAGS

build_dir="$AETHER_BUILD/glibc"
rm -rf "$build_dir"
mkdir -p "$build_dir"
cd "$build_dir"

# `--host` is `$AETHER_ARCH-aether`: the port's own name, which `config.sub`
# has been taught, and which is what makes glibc select `sysdeps/aether` at all
# Match the distribution's merged /usr while retaining the interpreter path.
libc_cv_slibdir=/usr/lib libc_cv_rtlddir=/lib "$AETHER_SOURCE/configure" \
	--host="$AETHER_ARCH-aether" \
	--build=x86_64-unknown-linux-gnu \
	--prefix=/usr \
	--disable-werror \
	CC="$cc" CXX="$cxx" \
	AR="$AETHER_AR" RANLIB="$AETHER_AR s" NM=llvm-nm \
	OBJDUMP="$AETHER_OBJDUMP" READELF=llvm-readelf STRIP="$AETHER_STRIP" \
	OBJCOPY="$AETHER_OBJCOPY" \
	CFLAGS="-O2 $AETHER_SYSTEM_CFLAGS -fno-stack-protector -g"

# The build gets the crt directory; the configure above did not. See the note
# on `$build_cc`.
make "$build_dir/libc-modules.h" CC="$build_cc"
make -j"$AETHER_BUILD_JOBS" CC="$build_cc"
make install DESTDIR="$DESTDIR" CC="$build_cc"

# Compile locale data on the host for the little-endian guest architectures.
locale_dir="$DESTDIR/usr/lib/locale/C.utf8"
install -d "$locale_dir"
I18NPATH="$AETHER_SOURCE/localedata" "${LOCALEDEF:-localedef}" \
    --little-endian -i C -f UTF-8 "$locale_dir"

# `libcap.pc`, which is the half of the libcap answer that is not a header.
#
install -d "$DESTDIR/usr/lib/pkgconfig"
install -m 644 "$ports_dir/sysdeps/aether/libcap.pc" \
	"$DESTDIR/usr/lib/pkgconfig/libcap.pc"
