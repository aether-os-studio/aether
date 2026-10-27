#!/bin/sh
# Build the upstream compositors/greeter against Aether's libc and the same
# distribution libraries the rootfs uses. Meson must never run a target probe
set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
aether_require_builtins
: "${AETHER_SOURCE:?}"
: "${AETHER_BUILD:?}"
: "${AETHER_SYSROOT:?}"
: "${DESTDIR:?}"
case "$AETHER_ARCH" in
    x86_64)
        cpu_family=x86_64 machine_args="'-mno-red-zone', '-march=x86-64', '-mtune=generic'"
        loader=/lib/ld-linux-x86-64.so.2 ;;
    aarch64)
        cpu_family=aarch64 machine_args="'-march=armv8-a', '-mtune=generic'"
        loader=/lib/ld-linux-aarch64.so.1 ;;
    *)
        echo "build-desktop: no distribution dependencies for $AETHER_ARCH" >&2
        exit 1 ;;
esac
export cpu_family machine_args loader
component=${1:?expected umbriel or noctalia-greeter}
case "$component" in
    umbriel) options='-Dtests=disabled -Dtest_ipc=disabled -Djemalloc=disabled' ;;
    noctalia-greeter) options='' ;;
    *) echo "build-desktop: unknown component $component" >&2; exit 1 ;;
esac

if [ "$component" = noctalia-greeter ]; then
    for source_patch in "$tools_dir"/../ports/noctalia-greeter/*.patch; do
        if patch -d "$AETHER_SOURCE" -p1 --forward --dry-run --silent < "$source_patch"; then
            patch -d "$AETHER_SOURCE" -p1 --forward < "$source_patch"
        else
            # A repeated build can reuse the already patched checkout.
            patch -d "$AETHER_SOURCE" -p1 -R --dry-run --silent < "$source_patch"
        fi
    done
fi

# These are development files as well as runtime libraries. fetch-distro
# excludes Linux's glibc, preserving the port installed by our prerequisite.
# A fresh tree has none of these until the image step, which runs later.
# gcc brings C++ headers that match the distribution's libstdc++.
if [ ! -f "$AETHER_SYSROOT/usr/lib/pkgconfig/wlroots-0.20.pc" ] ||
   [ ! -f "$AETHER_SYSROOT/usr/lib/pkgconfig/librsvg-2.0.pc" ] ||
   [ ! -f "$AETHER_SYSROOT/usr/lib/pkgconfig/epoxy.pc" ] ||
   [ ! -d "$AETHER_SYSROOT/usr/include/c++" ] ||
   [ ! -f "$AETHER_SYSROOT/usr/include/stb/stb_image_resize2.h" ]; then
    python3 "$tools_dir/fetch-distro.py" --arch "$AETHER_ARCH" --root "$AETHER_SYSROOT" \
        --sysroot "$AETHER_SYSROOT" --cache "$AETHER_SYSROOT/../distro-cache" \
        wlroots0.20 tomlplusplus nlohmann-json stb librsvg libepoxy gcc
fi
scanner="$tools_dir/../../build/host/bin/wayland-scanner"
if [ ! -x "$scanner" ]; then
    "$tools_dir/build-wayland-scanner.sh"
fi

mkdir -p "$AETHER_BUILD"
mkdir -p "$AETHER_BUILD/compiler-runtime"
# The split Arch libgcc runtime package provides the SONAME but its compiler
# package owns the link name. Supply that name only in the build directory.
ln -sf "$AETHER_SYSROOT/usr/lib/libgcc_s.so.1" \
    "$AETHER_BUILD/compiler-runtime/libgcc_s.so"
export AETHER_CC AETHER_CXX AETHER_CRT_DIR AETHER_TRIPLE
python3 - "$AETHER_BUILD/cross.ini" "$AETHER_SYSROOT" "$scanner" <<'PY'
import os
import sys
from pathlib import Path

cross, root, scanner = map(lambda p: str(Path(p).resolve()), sys.argv[1:])
crt = os.environ['AETHER_CRT_DIR']
flags = [f'--target={os.environ["AETHER_TRIPLE"]}', f'--sysroot={root}',
         f'--gcc-install-dir={crt}', '-fuse-ld=lld', f'-L{root}/usr/lib',
         f'-L{root}/lib', f'-L{Path(cross).parent}/compiler-runtime',
         f'-isystem {root}/usr/include',
         '-Wno-unused-command-line-argument']
# libgcc supplies compiler runtime objects and C++ headers, while -L above
# chooses the distribution's libstdc++. Neither the host libc nor its loader
# The sysroot's own include directory is named outright: a compiler that does
# not search it -- a wrapper that replaces the system include paths with its
# own -- cannot find the headers of the distribution it is building against.
# Prefer the distribution's C++ headers: they must match its libstdc++.
cxx_flags = []
for headers in sorted(Path(root, 'usr/include/c++').glob('[0-9]*')):
    machine = [p.parent.parent for p in headers.glob('*/bits/c++config.h')]
    cxx_flags = ['-nostdinc++', f'-isystem{headers}'] + \
        [f'-isystem{m}' for m in machine] + [f'-isystem{headers}/backward']
Path(cross).write_text(f'''[binaries]
c = {repr([os.environ['AETHER_CC']] + flags)}
cpp = {repr([os.environ['AETHER_CXX']] + cxx_flags + flags)}
pkg-config = ['pkg-config', '--define-variable=prefix={root}/usr']
wayland-scanner = '{scanner}'

[host_machine]
system = 'linux'
cpu_family = '{os.environ['cpu_family']}'
cpu = '{os.environ['cpu_family']}'
endian = 'little'

[properties]
needs_exe_wrapper = true
pkg_config_libdir = ['{root}/usr/lib/pkgconfig', '{root}/usr/share/pkgconfig']

[built-in options]
# Override upstream release builds using -march=native: the build host's
# optional instruction set is not the target kernel's userspace ABI.
c_args = [{os.environ['machine_args']}]
cpp_args = [{os.environ['machine_args']}]
c_link_args = ['-Wl,--dynamic-linker={os.environ['loader']}', '-Wl,-z,max-page-size=4096']
cpp_link_args = ['-Wl,--dynamic-linker={os.environ['loader']}', '-Wl,-z,max-page-size=4096']
''')
PY
unset PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR
# options consists only of the fixed options selected above.
setup_option=
[ ! -f "$AETHER_BUILD/meson/meson-private/coredata.dat" ] || setup_option=--wipe
meson setup $setup_option "$AETHER_BUILD/meson" "$AETHER_SOURCE" \
    --cross-file "$AETHER_BUILD/cross.ini" --prefix=/usr --libdir=lib \
    --buildtype=release --wrap-mode=nodownload $options
meson compile -C "$AETHER_BUILD/meson" -j "$AETHER_BUILD_JOBS"
DESTDIR="$DESTDIR" meson install -C "$AETHER_BUILD/meson" --no-rebuild
