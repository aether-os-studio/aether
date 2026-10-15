#!/bin/sh
# Build the graphical session, the program a boot that does not name an init is
# handed to.

set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"

# shellcheck source=toolchain.sh
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
aether_require_builtins

: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_SYSROOT:?AETHER_SYSROOT must be set}"
: "${DESTDIR:?DESTDIR must be set}"

sysroot="$AETHER_SYSROOT"
[ -f "$sysroot/usr/lib/libc.a" ] || {
	echo "build-session.sh: $sysroot has no static libc" >&2
	exit 1
}

# The two header sets a libc program needs, named rather than reached through
# the compiler's own default search: this builds with the host's clang, and the
compiler_headers="$("$AETHER_CC" --target="$AETHER_TRIPLE" -print-file-name=include)"

# The same flags a libc-linked verification program is built with, for the same
# reason: this is that kind of program. Written out rather than shared because
mkdir -p "$AETHER_BUILD/session"
object="$AETHER_BUILD/session/main.o"
"$AETHER_CC" --target="$AETHER_TRIPLE" $AETHER_SYSTEM_CFLAGS \
	-O3 -fno-builtin -fstack-protector-strong -ffreestanding \
	-nostdinc -Wall -Wextra -Werror -Wshadow -Wconversion \
	-Wstrict-prototypes -D_GNU_SOURCE \
	-I"$root/sys/include" \
	-isystem "$sysroot/usr/include" \
	-isystem "$compiler_headers" \
	-c "$root/user/session/main.c" -o "$object"

# Static, and deliberately: this is the program `/init` hands the machine to
# across a `switch_root`, so it is the one nothing may have to load another file
program="$AETHER_BUILD/session/aether-session"
"$AETHER_LD" -nostdlib -static --build-id=none -z max-page-size=4096 \
	-e _start -o "$program" \
	"$sysroot/usr/lib/crt1.o" "$sysroot/usr/lib/crti.o" "$object" \
	--start-group "$sysroot/usr/lib/libc.a" "$sysroot/usr/lib/libc_nonshared.a" \
	"$AETHER_BUILTINS" "$AETHER_CRT_DIR/libgcc_eh.a" --end-group \
	"$sysroot/usr/lib/crtn.o"

mkdir -p "$DESTDIR/usr/sbin"
cp "$program" "$DESTDIR/usr/sbin/aether-session"
chmod 0755 "$DESTDIR/usr/sbin/aether-session"
