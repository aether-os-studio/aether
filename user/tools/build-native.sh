#!/bin/sh
# Build one native Aether userland component.
#

set -eu

component="$1"
port="${2:-}"

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"

# shellcheck source=toolchain.sh
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"

: "${DESTDIR:?DESTDIR must be set}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_LIBDIR:?AETHER_LIBDIR must be set}"

# `drivers` is on the path so that a driver can name a shared driver-tree
# header as `<virtio/transport.h>`: the directories below it are libraries and
CPPFLAGS="-I$root/sys/include -I$root/sys/libnative/include \
-I$root/sys/libdriver/include -I$root/sys/libdevice/include \
-I$root/drivers/block/libblockfs/include -I$root/drivers/gpu/libdrmdrv/include \
-I$root/drivers/usb/include \
-I$root/drivers"
CFLAGS="-fPIC -std=c11 -O3 -g -ffreestanding -fno-builtin -fno-stack-protector \
-fno-common -Wall -Wextra -Werror -Wshadow -Wconversion -Wstrict-prototypes \
-MMD -MP --target=$AETHER_BARE_TRIPLE $AETHER_BARE_CFLAGS"
ASFLAGS="-g --target=$AETHER_BARE_TRIPLE $AETHER_BARE_CFLAGS -MMD -MP"


objects_dir="$AETHER_BUILD/$component"
mkdir -p "$objects_dir"

compile() {
	mkdir -p "$(dirname "$2")"
	"$AETHER_CC" $CPPFLAGS $CFLAGS -c "$1" -o "$2"
}

assemble() {
	mkdir -p "$(dirname "$2")"
	"$AETHER_CC" $CPPFLAGS $ASFLAGS -c "$1" -o "$2"
}

# Compile every source matched by the given globs and print the object list.
# Globs that match nothing are skipped, so a component can list optional
compile_tree() {
	sources=""
	for pattern in "$@"; do
		for source in $pattern; do
			[ -f "$source" ] || continue
			relative="${source#"$root"/}"
			object="$objects_dir/$(echo "$relative" | tr / _).o"
			sources="$sources $object"
			case "$source" in
			*.S) pool_add assemble "$source" "$object" ;;
			*) pool_add compile "$source" "$object" ;;
			esac
		done
	done
	pool_drain
	echo "$sources"
}

install_program() {
	mkdir -p "$DESTDIR$(dirname "$2")"
	cp "$1" "$DESTDIR$2"
	chmod 0755 "$DESTDIR$2"
}

link_program() {
	# The kernel only needs to load init. All other processes can use the
	# shared libraries installed by their xbstrap prerequisites.
	if [ "$component" = init ]; then
		"$AETHER_LD" -nostdlib -static --build-id=none \
			-T "$root/user/arch/$AETHER_ARCH/program.ld" \
			-o "$1" "$crt" $2 -L"$AETHER_LIBDIR" -ldevice -lnative -lsys
		return
	fi
	case "$component" in
	bus | ramfs | ext2) driver= ;;
	*) driver=-l:libdriver.so.1 ;;
	esac
	"$AETHER_LD" $AETHER_PIE_FLAGS -o "$1" "$crt" $2 -L"$AETHER_LIBDIR" \
		--as-needed $3 $driver -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
}

crt="$objects_dir/sys_libsys_arch_${AETHER_ARCH}_start.S.o"

shared_library() {
    soname="$component.so.1"
    "$AETHER_LD" -nostdlib -shared -z defs -z now -z relro --hash-style=sysv \
        -z max-page-size=4096 --build-id=none -soname "$soname" \
        -o "$DESTDIR/usr/lib/$soname" --whole-archive "$DESTDIR/usr/lib/$component.a" \
        --no-whole-archive -L"$AETHER_LIBDIR" --as-needed "$@"
}

case "$component" in
libsys)
	objects=$(compile_tree "$root/sys/libsys/*.c" \
		"$root/sys/libsys/arch/$AETHER_ARCH/*.c")
	pool_add assemble "$root/sys/libsys/arch/$AETHER_ARCH/syscall.S" \
		"$objects_dir/sys_libsys_arch_${AETHER_ARCH}_syscall.S.o"
	pool_drain
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	# shellcheck disable=SC2086
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libsys.a" $objects \
		"$objects_dir/sys_libsys_arch_${AETHER_ARCH}_syscall.S.o"
	cp -R "$root/sys/include/aether" "$DESTDIR/usr/include/"
	shared_library
	;;
libnative)
	# What a native component needs when it is not one thread answering one
	# request at a time: a lock two of its threads can share, and the
	objects=$(compile_tree "$root/sys/libnative/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/aether"
	# shellcheck disable=SC2086
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libnative.a" $objects
	# Into an `aether` directory the syscall library has already made, which
	# is why this copies the contents and not the directory: `cp -R` of the
	cp -R "$root/sys/libnative/include/aether/." "$DESTDIR/usr/include/aether/"
	shared_library -l:libsys.so.1
	;;
libauth)
	: "${AETHER_SOURCE:?Monocypher source directory required}"
	CPPFLAGS="$CPPFLAGS -I$root/user/auth/include -I$AETHER_SOURCE/src"
	objects=$(compile_tree "$root/user/auth/password.c")
	"$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS -Os \
		-fPIC -ffreestanding -fno-builtin -ffunction-sections -fdata-sections \
		-c "$AETHER_SOURCE/src/monocypher.c" -o "$objects_dir/monocypher.o"
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/aether"
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libauth.a" $objects "$objects_dir/monocypher.o"
	cp "$root/user/auth/include/aether/password.h" "$DESTDIR/usr/include/aether/"
	install -Dm644 "$AETHER_SOURCE/LICENCE.md" \
		"$DESTDIR/usr/share/licenses/monocypher/LICENCE.md"
	;;
libdevice)
	objects=$(compile_tree "$root/sys/libdevice/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libdevice.a" $objects
	cp -R "$root/sys/libdevice/include/aether" "$DESTDIR/usr/include/"
	shared_library -l:libnative.so.1 -l:libsys.so.1
	;;
libdriver)
	objects=$(compile_tree "$root/sys/libdriver/*.c" \
		"$root/sys/libdriver/arch/$AETHER_ARCH/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	# shellcheck disable=SC2086
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libdriver.a" $objects
	cp -R "$root/sys/libdriver/include/aether" "$DESTDIR/usr/include/"
	shared_library -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
	;;
libcdev)
	CPPFLAGS="-I$root/drivers/libcdev/include $CPPFLAGS"
	objects=$(compile_tree "$root/drivers/libcdev/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libcdev.a" $objects
	cp "$root/drivers/libcdev/include/"*.h "$DESTDIR/usr/include/"
	;;
liblcompat)
	: "${AETHER_SOURCE:?Linux source directory required}"
	compat="$root/drivers/lcompat"
	sdk="$DESTDIR/usr/include/lcompat"
	mkdir -p "$sdk" "$DESTDIR/usr/lib"
	cp -R "$compat/include/linux" "$sdk/"
	cp "$compat/include/lcompat/"*.h "$sdk/"
	while IFS= read -r header || [ -n "$header" ]; do
		case "$header" in ''|'#'*) continue ;; esac
		install -D -m644 "$AETHER_SOURCE/$header" "$sdk/${header#include/}"
	done < "$compat/headers.list"
	CPPFLAGS="-I$compat/include -I$sdk -I$sdk/uapi -I$root/drivers/libcdev/include $CPPFLAGS"
	objects=$(compile_tree "$compat/*.c")
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/liblcompat.a" $objects
	;;
libdrmdrv)
	# DRM, in the shape a compositor already asks for it. A library and not a
	# service, the way libblockfs is: what it holds is somebody else's
	objects=$(compile_tree "$root/drivers/gpu/libdrmdrv/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	# shellcheck disable=SC2086
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libdrmdrv.a" $objects
	cp "$root/drivers/gpu/libdrmdrv/include/"*.h "$DESTDIR/usr/include/"
	;;
libsnd)
	CPPFLAGS="-I$root/drivers/sound/libsnd/include $CPPFLAGS"
	objects=$(compile_tree "$root/drivers/sound/libsnd/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libsnd.a" $objects
	cp "$root/drivers/sound/libsnd/include/snd.h" "$DESTDIR/usr/include/"
	;;
libvirtio)
	# The virtio transport, which is a library and not a driver: a machine's
	# virtio devices are reached the same way whatever is on the other end of
	objects=$(compile_tree "$root/drivers/virtio/*.c" \
		"$root/drivers/virtio/*/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/virtio"
	# shellcheck disable=SC2086
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libvirtio.a" $objects
	cp "$root/drivers/virtio/transport.h" "$DESTDIR/usr/include/virtio/"
	shared_library -l:libdriver.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
	;;
libusb)
	objects=$(compile_tree "$root/drivers/usb/libusb/*.c")
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/aether"
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/libusb.a" $objects
	cp "$root/drivers/usb/include/aether/"*.h "$DESTDIR/usr/include/aether/"
	shared_library -l:libdriver.so.1 -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1
	;;
virtio-net | virtio-gpu | virtio-blk)
    case "$component" in
    virtio-gpu)
        group=gpu; interface=display
        CPPFLAGS="$CPPFLAGS -I$root/drivers/libcdev/include -idirafter $AETHER_LIBDIR/../include"
        ;;
    virtio-blk) group=block; interface=blockserver ;;
    virtio-net) group=net; interface=netserver ;;
    esac
    objects=$(compile_tree "$root/drivers/$group/$component/*.c")
    mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/$group/$component"
    # shellcheck disable=SC2086
    "$AETHER_AR" rcs "$DESTDIR/usr/lib/lib$component.a" $objects
    cp "$root/drivers/$group/$component/"*.h "$DESTDIR/usr/include/$group/$component/"
    mkdir -p "$DESTDIR/usr/include/$group/$interface"
    cp "$root/drivers/$group/$interface/device.h" "$DESTDIR/usr/include/$group/$interface/"
    ;;
liblwip)
	: "${AETHER_SOURCE:?AETHER_SOURCE must name the downloaded lwIP source}"
	CPPFLAGS="$CPPFLAGS -I$root/drivers/net/lwip/include -I$AETHER_SOURCE/src/include"
	objects=$(compile_tree "$root/drivers/net/lwip/port.c")
	CFLAGS="$CFLAGS -Wno-conversion -Wno-shadow -Wno-unused-parameter -Wno-tautological-constant-out-of-range-compare"
	objects="$objects $(compile_tree "$AETHER_SOURCE/src/core/*.c" \
		"$AETHER_SOURCE/src/core/ipv4/*.c" \
		"$AETHER_SOURCE/src/core/ipv6/*.c" \
		"$AETHER_SOURCE/src/netif/ethernet.c")"
	mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include"
	"$AETHER_AR" rcs "$DESTDIR/usr/lib/liblwip.a" $objects
	cp -R "$AETHER_SOURCE/src/include/." "$DESTDIR/usr/include/"
	cp -R "$root/drivers/net/lwip/include/aether/." "$DESTDIR/usr/include/aether/"
	# Keep platform headers apart from libc's stdio/string/stdlib headers.
	mkdir -p "$DESTDIR/usr/include/aether-lwip"
	cp -R "$root/drivers/net/lwip/include/." "$DESTDIR/usr/include/aether-lwip/"
	mkdir -p "$DESTDIR/usr/share/licenses/aether-lwip"
	cp "$AETHER_SOURCE/COPYING" "$DESTDIR/usr/share/licenses/aether-lwip/"
	;;
virtio-sound)
	CPPFLAGS="-I$root/drivers/sound/libsnd/include $CPPFLAGS"
	objects=$(compile_tree "$root/drivers/sound/virtio-sound/*.c")
	libraries="-l:libsnd.a -l:libvirtio.so.1"
	program="$objects_dir/virtio-sound.elf"
	destination=/drivers/virtio-sound.elf
	pool_add assemble "$root/sys/libsys/arch/$AETHER_ARCH/start.S" "$crt"
	pool_drain
	link_program "$program" "$objects" "$libraries"
	install_program "$program" "$destination"
	;;
busybox-native)
    pool_add assemble "$root/sys/libsys/arch/$AETHER_ARCH/start.S" "$crt"
    pool_drain
    commands="$root/user/ports/busybox/native"
    regex="$objects_dir/regex"
    : "${MUSL:?musl source required for regular expressions}"
    mkdir -p "$regex"
    sed -e '/^#include <features.h>/d' -e '/^#define __NEED_/d' \
        -e 's@#include <bits/alltypes.h>@#include <stddef.h>\ntypedef ptrdiff_t regoff_t;@' \
        "$MUSL/include/regex.h" > "$regex/regex.h"
    cp "$MUSL/src/regex/"*.h "$regex/"
    sed -i '/^#include <wchar.h>/d; /^#include <wctype.h>/d' "$regex/tre.h"
    (
        CPPFLAGS="$CPPFLAGS -I$regex -I$root/sys/libport/include -include $commands/regex-build.h"
        CFLAGS="--target=$AETHER_BARE_TRIPLE $AETHER_BARE_CFLAGS -fPIC -ffreestanding -fno-builtin -Dhidden= -O2"
        for unit in regcomp regexec regerror tre-mem; do
            sed -e '/^#include "locale_impl.h"/d' -e '/^#include <wchar.h>/d' \
                -e '/^#include <wctype.h>/d' -e 's/LCTRANS_CUR(s)/s/' \
                "$MUSL/src/regex/$unit.c" > "$regex/$unit.c"
            pool_add compile "$regex/$unit.c" "$regex/$unit.o"
        done
        pool_drain
    )
    CPPFLAGS="$CPPFLAGS -I$regex -I$root/user/auth/include"
    support=$(compile_tree "$commands/regex-support.c")
    "$AETHER_AR" rcs "$regex/libregex.a" "$regex/"*.o $support
    common=$(compile_tree "$commands/io.c")
    support=$(compile_tree "$commands/driver-load.c")
    "$AETHER_AR" rcs "$objects_dir/libload.a" $support
    for source in "$commands/"*.c; do
        command=$(basename "$source" .c)
        case "$command" in io | regex-support | driver-load) continue ;; esac
        objects=$(compile_tree "$source")
        link_program "$objects_dir/$command" "$common $objects" \
            "$regex/libregex.a $objects_dir/libload.a -lauth ${AETHER_BUILTINS:-}"
        install_program "$objects_dir/$command" "/usr/share/busybox/bin/$command"
    done
    mkdir -p "$DESTDIR/usr/share/licenses/busybox/musl"
    cp "$MUSL/COPYRIGHT" "$DESTDIR/usr/share/licenses/busybox/musl/COPYRIGHT"
    ;;
init | bus | ramfs | ext2 | ambus | dtb | console | tty | blockserver | netserver | display | simple | fbcon | ps2 | xhci | usbhid | lcompat-driver)
	pool_add assemble "$root/sys/libsys/arch/$AETHER_ARCH/start.S" "$crt"
	pool_drain

	libraries=""
	case "$component" in
	lcompat-driver)
		: "${AETHER_SOURCE:?Linux source directory required}"
		: "${port:?lcompat-driver needs a driver directory}"
		driver="$root/drivers/$port"
		name="${port##*/}"
		sdk="$AETHER_LIBDIR/../include/lcompat"
		CPPFLAGS="-I$sdk -I$sdk/uapi $CPPFLAGS -idirafter $AETHER_LIBDIR/../include"
		objects=$(compile_tree "$driver/*.c")
		# Kernel modules are GNU C. Keep Aether's strict warnings on the
		# adapter and use kernel warning conventions for upstream sources.
		CFLAGS="$CFLAGS -std=gnu11 -Wno-conversion -Wno-unused-parameter -DKBUILD_MODNAME=\"$name\""
		while IFS= read -r source || [ -n "$source" ]; do
			case "$source" in ''|'#'*) continue ;; esac
			object="$objects_dir/modules/$source.o"
			pool_add compile "$AETHER_SOURCE/$source" "$object"
			objects="$objects $object"
		done < "$driver/sources.list"
		pool_drain
		libraries="-l:liblcompat.a -l:libcdev.a"
		program="$objects_dir/$name.elf"
		destination=/drivers/$name.elf
		mkdir -p "$DESTDIR/usr/share/licenses/aether-$name"
		cp "$AETHER_SOURCE/LICENSES/preferred/GPL-2.0" "$DESTDIR/usr/share/licenses/aether-$name/"
		;;
	bus | ramfs)
		CPPFLAGS="$CPPFLAGS -I$root/user/auth/include"
		objects=$(compile_tree "$root/drivers/$component/*.c")
		program="$objects_dir/$component.elf"
		destination=/drivers/$component.elf
		if [ "$component" = bus ]; then
			destination=/sbin/bus.elf
			libraries="-lauth ${AETHER_BUILTINS:-}"
		fi
		;;
	init)
		objects=$(compile_tree "$root/user/init/*.c")
		program="$objects_dir/init.elf"
		destination=/sbin/init.elf
		;;
	ambus)
		objects=$(compile_tree "$root/ambus/*.c")
		program="$objects_dir/ambus.elf"
		destination=/sbin/ambus.elf
		;;
	dtb)
		objects=$(compile_tree "$root/drivers/dtb/*.c")
		program="$objects_dir/dtb.elf"
		destination=/drivers/dtb.elf
		;;
	console | tty)
		objects=$(compile_tree "$root/drivers/$component/*.c")
		program="$objects_dir/$component.elf"
		destination=/drivers/$component.elf
		;;
	ext2)
		objects=$(compile_tree "$root/drivers/block/ext2/*.c" \
			"$root/drivers/block/libblockfs/*.c")
		program="$objects_dir/ext2.elf"
		destination=/drivers/ext2.elf
		;;
	blockserver)
		objects=$(compile_tree "$root/drivers/block/blockserver/*.c" \
			"$root/drivers/block/usb-msc/*.c")
		libraries="-l:libvirtio-blk.a -l:libusb.so.1 -l:libvirtio.so.1"
		program="$objects_dir/blockserver.elf"
		destination=/drivers/blockserver.elf
		;;
	netserver)
		CPPFLAGS="$CPPFLAGS -I$AETHER_LIBDIR/../include/aether-lwip -I$AETHER_LIBDIR/../include"
		# Like USB mass storage in the block server, USB network cards are a
		# backend of the network server rather than a library of their own.
		objects=$(compile_tree "$root/drivers/net/netserver/*.c" \
			"$root/drivers/net/usb-rndis/*.c")
		libraries="-l:libvirtio-net.a -l:liblwip.a -l:libusb.so.1 -l:libvirtio.so.1"
		program="$objects_dir/netserver.elf"
		destination=/drivers/netserver.elf
		;;
	simple)
		CPPFLAGS="$CPPFLAGS -DAETHER_SIMPLE_DISPLAY"
		objects=$(compile_tree "$root/drivers/gpu/display/*.c" "$root/drivers/gpu/simple/*.c")
		program="$objects_dir/simple.elf"
		destination=/drivers/simple.elf
		;;
	display)
		# The graphics service links a replaceable device backend.
		objects=$(compile_tree "$root/drivers/gpu/display/*.c")
		libraries="-l:libvirtio-gpu.a -l:libdrmdrv.a -l:libcdev.a -l:libvirtio.so.1"
		program="$objects_dir/display.elf"
		destination=/drivers/display.elf
		;;
	fbcon)
		objects=$(compile_tree "$root/drivers/fbcon/*.c")
		program="$objects_dir/fbcon.elf"
		destination=/drivers/fbcon.elf
		;;
	ps2)
		# Port I/O capability is provided by libdriver's architecture backend.
		objects=$(compile_tree "$root/drivers/input/ps2/*.c")
		program="$objects_dir/ps2.elf"
		destination=/drivers/ps2.elf
		;;
	usbhid)
		objects=$(compile_tree "$root/drivers/input/usbhid/*.c")
		libraries="-l:libusb.so.1"
		program="$objects_dir/usbhid.elf"
		destination=/drivers/usbhid.elf
		;;
	xhci)
		objects=$(compile_tree "$root/drivers/usb/controllers/xhci/*.c")
		libraries="-l:libusb.so.1"
		program="$objects_dir/xhci.elf"
		destination=/drivers/xhci.elf
		;;
	esac
	link_program "$program" "$objects" "$libraries"
	install_program "$program" "$destination"
	;;
*)
	echo "build-native.sh: unknown component '$component'" >&2
	exit 1
	;;
esac
