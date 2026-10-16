#!/bin/sh
# Configure and build the shell an image with no distribution carries.
#

set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"

# shellcheck source=toolchain.sh
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
aether_require_builtins

: "${AETHER_SOURCE:?AETHER_SOURCE must be set}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${AETHER_SYSROOT:?AETHER_SYSROOT must be set}"
: "${DESTDIR:?DESTDIR must be set}"

# busybox builds in its own tree rather than out of it, so the tree xbstrap
# unpacked is the one that is configured and written to.
cd "$AETHER_SOURCE"

# A configuration is what an image asks for on top of nothing, so the base is
# the all-no one and the fragment is applied to it as an edit of each symbol.
fragment="$root/user/ports/busybox/config"
make allnoconfig >/dev/null
while read -r setting; do
	case "$setting" in CONFIG_*) ;; *) continue ;; esac
	symbol="${setting%%=*}"
	sed -E -i "s/^#? *$symbol(=.*| is not set)/$setting/" .config
done < "$fragment"
make oldconfig </dev/null >/dev/null
# A symbol this tree does not have is dropped by oldconfig without a word, and
# the applet it names would be built without it, so every one is read back.
while read -r setting; do
	case "$setting" in CONFIG_*=*) ;; *) continue ;; esac
	if ! grep -qxF "$setting" .config; then
		echo "busybox: $setting did not survive the configuration" >&2
		exit 1
	fi
done < "$fragment"

cc="$AETHER_CC --target=$AETHER_TRIPLE --sysroot=$AETHER_SYSROOT -fuse-ld=lld \
-B$AETHER_CRT_DIR -L$AETHER_CRT_DIR"

# The build tree is the source tree, so an object built from an earlier
# configuration would be linked into this one if it were left behind.
make clean >/dev/null 2>&1 || true
# One invocation for both: busybox relinks whenever `install` is asked for,
# and the link needs the same compiler the objects were built with.
make -j"$AETHER_BUILD_JOBS" install CONFIG_PREFIX="$DESTDIR/usr" \
	CC="$cc" HOSTCC="${AETHER_HOSTCC:-cc}" STRIP="$AETHER_STRIP" >/dev/null
