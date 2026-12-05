#!/bin/sh
set -eu
tools_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
aether_require_builtins
driver=$repo/drivers/${1:?expected driver directory}
family=${driver##*/}
shift
lib=$AETHER_SYSROOT/usr/lib
sdk=$lib/lcompat/$family
mkdir -p "$AETHER_BUILD"
"$AETHER_CC" --target="$AETHER_TRIPLE" --sysroot="$AETHER_SYSROOT" \
    $AETHER_SYSTEM_CFLAGS -O2 -Wall -Wextra -Werror -fPIC \
    -isystem "$sdk/include" -c "$driver/main.c" -o "$AETHER_BUILD/main.o"
"$AETHER_LD" -static --gc-sections --build-id=none -z max-page-size=4096 \
    -o "$AETHER_BUILD/$family" "$lib/crt1.o" "$lib/crti.o" "$AETHER_BUILD/main.o" \
    -L"$lib" --start-group -lc -lc_nonshared -llcompat-$family "$@" -ldriver -lnative -lsys \
    "$AETHER_BUILTINS" "$AETHER_CRT_DIR/libgcc_eh.a" --end-group "$lib/crtn.o"
install -Dm755 "$AETHER_BUILD/$family" "$DESTDIR/usr/lib/aether/drivers/$family"
install -Dm644 "$sdk/75-$family.rules" "$DESTDIR/usr/lib/udev/rules.d/75-$family.rules"
install -Dm644 "$driver/$family@.service" "$DESTDIR/usr/lib/systemd/system/$family@.service"
