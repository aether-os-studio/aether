#!/bin/sh
# Install the kernel's userspace headers into the target system root.
#

set -eu

: "${AETHER_SOURCE:?AETHER_SOURCE must be set}"
: "${AETHER_ARCH:?AETHER_ARCH must be set}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_SYSROOT:?AETHER_SYSROOT must be set}"
: "${DESTDIR:?DESTDIR must be set}"

hostcc="${AETHER_HOSTCC:-cc}"
jobs="${AETHER_BUILD_JOBS:-$(nproc 2>/dev/null || echo 4)}"

# Map the target architecture to Linux's headers_install name.
case "$AETHER_ARCH" in
    x86_64) kernel_arch=x86 ;;
    aarch64) kernel_arch=arm64 ;;
    riscv32 | riscv64) kernel_arch=riscv ;;
    *)
        echo "build-linux-headers.sh: no kernel architecture for '$AETHER_ARCH'" >&2
        exit 1
        ;;
esac

build="$AETHER_BUILD/headers"
mkdir -p "$build" "$DESTDIR"

# The build is kept out of the source tree, so that a source tree shared with
# another architecture's build is not written to by either of them.
make -C "$AETHER_SOURCE" O="$build" \
    ARCH="$kernel_arch" \
    HOSTCC="$hostcc" \
    -j"$jobs" \
    headers_install \
    INSTALL_HDR_PATH="$DESTDIR/usr"

# The second installation, for the C library's own build. The collect
# directory holds what this package installed and nothing else, so what is
private="$(dirname "${AETHER_SYSROOT%/}")/kernel-headers"
rm -rf "$private"
mkdir -p "$private"
cp -R "$DESTDIR/usr/include/." "$private/"
