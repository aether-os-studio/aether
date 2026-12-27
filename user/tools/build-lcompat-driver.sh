#!/bin/sh
set -eu
tools_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
driver=$repo/drivers/${1:?expected driver directory}
family=${driver##*/}
shift
lib=$AETHER_SYSROOT/usr/lib
sdk=$lib/lcompat/$family
mkdir -p "$AETHER_BUILD"
"$AETHER_CC" --target="$AETHER_TRIPLE" --sysroot="$AETHER_SYSROOT" \
    $AETHER_SYSTEM_CFLAGS -O2 -Wall -Wextra -Werror -ffreestanding \
    -fno-builtin -fno-stack-protector -fPIC -isystem "$sdk/include" \
    -I"$repo/drivers/lcompat/lkl/include" \
    -include "$repo/drivers/lcompat/lkl/include/lkl-build.h" \
    -I"$repo/sys/include" -I"$repo/sys/libnative/include" \
    -I"$repo/sys/libdriver/include" -I"$repo/sys/libdevice/include" -I"$repo/drivers/usb/include" \
    -c "$driver/main.c" -o "$AETHER_BUILD/main.o"
"$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
    -c "$repo/sys/libsys/arch/$AETHER_ARCH/start.S" -o "$AETHER_BUILD/start.o"
"$AETHER_LD" -static --gc-sections --build-id=none -z max-page-size=4096 \
    -T "$repo/user/arch/$AETHER_ARCH/program.ld" \
    -o "$AETHER_BUILD/$family.elf" "$AETHER_BUILD/start.o" "$AETHER_BUILD/main.o" \
    -L"$lib" --start-group -llcompat-"$family" "$@" -ldriver -ldevice -lnative -lsys \
    ${AETHER_BUILTINS:+"$AETHER_BUILTINS"} --end-group
install -Dm755 "$AETHER_BUILD/$family.elf" "$DESTDIR/drivers/$family.elf"
