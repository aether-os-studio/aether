#!/bin/sh
# Pack a UEFI boot disk: one FAT32 filesystem over the whole image, with no
# partition table, holding GRUB, the kernel and the initramfs. `dd` it to USB.
#
# usage: make-boot-image.sh <platform> <out.img> <grub-mkimage> <module-dir>
#                           <grub.cfg> <kernel> [initramfs] [extra-dir]
# platform is arm64-efi or x86_64-efi; extra-dir lands on the filesystem root.

set -eu

platform="$1"
out="$2"
mkimage="$3"
modules="$4"
config="$5"
kernel="$6"
initramfs="${7:-}"
extra="${8:-}"

case "$platform" in
arm64-efi) loader=BOOTAA64.EFI ;;
x86_64-efi) loader=BOOTX64.EFI ;;
*)
	echo "make-boot-image.sh: unknown platform '$platform'" >&2
	exit 1
	;;
esac

work="$out.d"
rm -rf "$work"
mkdir -p "$work"
trap 'rm -rf "$work"' EXIT

serial=$(od -An -N4 -tx4 /dev/urandom | tr -d ' \n')
uuid="$(echo "$serial" | cut -c1-4)-$(echo "$serial" | cut -c5-8)"
cat >"$work/early.cfg" <<EOF
search --no-floppy --fs-uuid --set=root $uuid
set prefix=(\$root)/boot/grub
EOF
"$mkimage" -O "$platform" -p /boot/grub -c "$work/early.cfg" -d "$modules" \
	-o "$work/$loader" part_msdos part_gpt fat normal configfile linux test \
	echo search all_video

bytes=$(du -cb "$work/$loader" "$kernel" $initramfs ${extra:+"$extra"} |
	tail -n1 | cut -f1)
# Room for FAT metadata, and at least 64 MiB so mformat picks FAT32.
mib=$((bytes / 1048576 + 32))
[ "$mib" -ge 64 ] || mib=64

rm -f "$out"
truncate -s $((mib * 1048576)) "$out"
mformat -i "$out" -F -v AETHER -N "$serial" -T $((mib * 2048)) -h 64 -s 32 ::
mmd -i "$out" ::/EFI ::/EFI/BOOT ::/boot ::/boot/grub
mcopy -i "$out" "$work/$loader" ::/EFI/BOOT/$loader
mcopy -i "$out" "$config" ::/boot/grub/grub.cfg
mcopy -i "$out" "$kernel" ::/boot/aether
[ -z "$initramfs" ] || mcopy -i "$out" "$initramfs" ::/boot/initramfs.cpio
[ -z "$extra" ] || mcopy -s -o -i "$out" "$extra"/* ::/
