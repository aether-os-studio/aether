#!/bin/sh
# Build `wayland-scanner` for the host, because the one program in this tree
# that speaks a Wayland protocol generates C with it while it is being built.

set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"
src="${AETHER_HOST_SRC:-$root/build/host-src}"
output="${AETHER_HOST_TOOLS:-$root/build/host}"
jobs="${AETHER_BUILD_JOBS:-$(nproc 2>/dev/null || echo 4)}"
host_cc="${AETHER_HOSTCC:-cc}"

version=1.23.1
digest=864fb2a8399e2d0ec39d56e9d9b753c093775beadc6022ce81f441929a81e5ed
url=https://gitlab.freedesktop.org/wayland/wayland/-/releases/1.23.1/downloads/
name="wayland-$version"

if [ -x "$output/bin/wayland-scanner" ]; then
	echo "build-wayland-scanner.sh: $output/bin/wayland-scanner is already built"
	exit 0
fi

if [ ! -f "$src/$name.tar.xz" ]; then
	echo "build-wayland-scanner.sh: $src/$name.tar.xz is missing" >&2
	echo "  fetch it from $url" >&2
	echo "  and check it: sha256sum $name.tar.xz  ($digest)" >&2
	exit 1
fi

# The scanner is linked against expat, which is a host library and is what
# `shell.nix` provides it for. Asking here rather than failing deep inside
if ! pkg-config --exists expat; then
	echo "build-wayland-scanner.sh: no host expat." >&2
	echo "  wayland-scanner parses the protocol XML with it, and the scanner" >&2
	echo "  is a host program, so the host needs the library. It is in" >&2
	echo "  shell.nix; the shell this is running in does not have it." >&2
	exit 1
fi

# Where that expat's shared object is, recorded into the scanner as an rpath.
#
expat_libdir="$(pkg-config --variable=libdir expat)"

# Unpacked again every run, so that what is configured is the release rather
# than whatever a previous run left behind in the directory.
rm -rf "$src/$name"
mkdir -p "$src" "$output"
tar -xf "$src/$name.tar.xz" -C "$src"

build="$src/$name/host-build"
mkdir -p "$build"

# No cross file and no flags of the target's: this is an ordinary native build
# and meson's defaults are the right ones for it.
LDFLAGS="-Wl,-rpath,$expat_libdir"
export LDFLAGS

meson setup "$build" "$src/$name" \
	--prefix="$output" \
	--wrap-mode=nodownload \
	-Dlibraries=false \
	-Dscanner=true \
	-Dtests=false \
	-Ddocumentation=false \
	-Ddtd_validation=false

ninja -C "$build" -j "$jobs"

meson install -C "$build" --no-rebuild

# The installed `.pc` names the scanner by the path it was installed to, which
# is inside the build tree. Nothing here reads it -- this tree runs the scanner
scanner_pc="$output/lib/pkgconfig/wayland-scanner.pc"
if [ -f "$scanner_pc" ]; then
	sed -i "s|^wayland_scanner=.*|wayland_scanner=wayland-scanner|" "$scanner_pc"
fi

echo "build-wayland-scanner.sh: installed $output/bin/wayland-scanner"
