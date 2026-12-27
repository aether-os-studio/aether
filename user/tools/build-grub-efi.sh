#!/bin/sh
# Build GRUB for a UEFI target: its modules for the
# target, and the host programs (`grub-mkimage`, `grub-mkrescue`) that pack
# them into a bootable image.
#
# A distribution's GRUB carries one platform, often BIOS only, and the ports
# boot `arm64-efi` and `x86_64-efi`, so the tree builds those itself. The
# host tools of a GRUB build can write an image for any platform; what they need
# is the target's module directory, which is what this produces.
#
# usage: build-grub-efi.sh <arch>      (aarch64, x86_64)

set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"
src="${AETHER_HOST_SRC:-$root/build/host-src}"
jobs="${AETHER_BUILD_JOBS:-$(nproc 2>/dev/null || echo 4)}"

arch="${1:?usage: build-grub-efi.sh <arch>}"
case "$arch" in
aarch64)
	grub_target=aarch64
	platform=arm64-efi
	cross="${AETHER_GRUB_CROSS:-aarch64-unknown-linux-gnu-}"
	;;
x86_64)
	grub_target=x86_64
	platform=x86_64-efi
	cross="${AETHER_GRUB_CROSS:-}"
	;;
*)
	echo "build-grub-efi.sh: no UEFI GRUB platform for '$arch'" >&2
	exit 1
	;;
esac

output="${AETHER_GRUB_PREFIX:-$root/build/host/grub-$platform}"

version=2.12
digest=f3c97391f7c4eaa677a78e090c7e97e6dc47b16f655f04683ebd37bef7fe0faa
url=https://ftp.gnu.org/gnu/grub/grub-$version.tar.xz
name="grub-$version"

if [ -x "$output/bin/grub-mkrescue" ] &&
	[ -f "$output/lib/grub/$platform/linux.mod" ]; then
	exit 0
fi

mkdir -p "$src"
if [ ! -f "$src/$name.tar.xz" ]; then
	echo "build-grub-efi.sh: fetching $url" >&2
	curl -sSfL -o "$src/$name.tar.xz.part" "$url"
	mv "$src/$name.tar.xz.part" "$src/$name.tar.xz"
fi
if ! echo "$digest  $src/$name.tar.xz" | sha256sum -c - >/dev/null 2>&1; then
	echo "build-grub-efi.sh: $src/$name.tar.xz does not match $digest" >&2
	exit 1
fi

for program in "${cross}gcc" "${cross}objcopy" "${cross}nm" "${cross}strip"; do
	if ! command -v "$program" >/dev/null 2>&1; then
		echo "build-grub-efi.sh: '$program' was not found; it is in shell.nix" >&2
		exit 1
	fi
done

rm -rf "$src/$name-$platform"
mkdir -p "$src/$name-$platform"
tar -xf "$src/$name.tar.xz" -C "$src/$name-$platform" --strip-components=1
# 2.12's release tarball omits a file its build reads; upstream's fix is the
# empty file itself.
touch "$src/$name-$platform/grub-core/extra_deps.lst"

cd "$src/$name-$platform"
# Nix's compiler wrappers default to PIE, which GRUB's fixed-address links reject.
export NIX_HARDENING_ENABLE=""
# The target's compiler builds the modules; the host's builds the programs.
./configure --prefix="$output" --target="$grub_target" --with-platform=efi \
	--disable-werror --disable-nls --disable-grub-mount \
	--disable-grub-mkfont --disable-device-mapper --disable-libzfs \
	--disable-liblzma CC="${AETHER_HOSTCC:-cc}" \
	TARGET_CC="${cross}gcc" TARGET_OBJCOPY="${cross}objcopy" \
	TARGET_NM="${cross}nm" TARGET_STRIP="${cross}strip" \
	TARGET_RANLIB="${cross}ranlib" >configure.log 2>&1 || {
	tail -30 configure.log >&2
	exit 1
}
make -j"$jobs" >build.log 2>&1 || {
	tail -40 build.log >&2
	exit 1
}
make install >install.log 2>&1
echo "build-grub-efi.sh: installed $platform GRUB into $output"
