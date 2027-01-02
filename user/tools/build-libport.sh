#!/bin/sh
# Freestanding source compatibility for ported commands.
set -eu
tools_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$tools_dir/../.." && pwd)
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
src="$root/sys/libport"
mkdir -p "$AETHER_BUILD" "$DESTDIR/usr/lib" "$DESTDIR/usr/include/aether/port"
cd "$AETHER_BUILD"
compile() {
    "$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
        -fPIC -ffreestanding -nostdinc -fno-stack-protector -fno-builtin \
        -ffunction-sections -fdata-sections -fno-common -O2 -g -std=gnu11 \
        -Wall -Wextra -Werror -D__aether__=1 -I"$src/include" \
        -I"$root/sys/include" -I"$root/sys/libnative/include" \
        -I"$root/sys/libdevice/include" -I"$root/user/ports" \
        -isystem "$("$AETHER_CC" -print-resource-dir)/include" "$@"
}
objects="jump.o"
for file in "$src/"*.c; do
    [ "$file" != "$src/entry.c" ] || continue
    objects="$objects ${file##*/}.o"
    pool_add compile -c "$file" -o "${file##*/}.o"
done
net_object="$AETHER_BUILD/native-net.o"
pool_add compile -I"$root/user/ports/native-net" \
    -c "$root/user/ports/native-net/net.c" -o "$net_object"
objects="$objects $net_object"
case "$AETHER_ARCH" in
    riscv*) cpu=riscv ;;
    *) cpu=$AETHER_ARCH ;;
esac
mkdir -p scan
sed -e '/#include <features.h>/c\#undef INFINITY\n#undef NAN' -e '/#define __NEED_/d' \
    -e 's@#include <bits/alltypes.h>@typedef float float_t; typedef double double_t;@' \
    "$MUSL/include/math.h" > math.h
cp math.h "$DESTDIR/usr/include/"
cat >> "$DESTDIR/usr/include/math.h" <<'EOF'
#ifndef FP_NAN
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#endif
#if defined(__cplusplus) && defined(AETHER_LIBCXX)
#undef isnan
#undef isinf
#undef isfinite
#undef signbit
#undef isgreater
#undef isgreaterequal
#undef isless
#undef islessequal
#undef islessgreater
#undef isunordered
#include <c++/v1/math.h>
#endif
EOF
install -Dm644 "$MUSL/include/sys/sysmacros.h" "$DESTDIR/usr/include/sys/sysmacros.h"
cp "$MUSL/src/internal/libm.h" "$MUSL/arch/generic/fp_arch.h" scan/
cp "$src/scan.h" scan/shgetc.h
for unit in stdio/vfscanf internal/intscan internal/floatscan stdlib/strtol stdlib/strtod; do
    name=${unit##*/}
    sed -e '/^#include "stdio_impl.h"/d; /^#include "intscan.h"/d; /^#include "floatscan.h"/d' \
        -e '/^#include <wctype.h>/d; /^weak_alias(/d' \
        -e '/FLOCK(f);/d; /FUNLOCK(f);/d; /if (!f->rpos)/d' \
        -e 's/\<FILE\>/struct port_scan/g; s/^int vfscanf(/int port_scan_input(/' \
        "$MUSL/src/$unit.c" >"scan/$name.c"
    pool_add compile -I. -Wno-sign-compare -Wno-empty-body -Wno-parentheses \
        -c "scan/$name.c" -o "scan/$name.o"
    objects="$objects scan/$name.o"
done
# The scanner must be usable before libm is loaded.
for name in fabsl scalbn scalbnl fmodl copysignl __fpclassifyl; do
    pool_add compile -I. -Iscan -Wno-unused-but-set-variable -fvisibility=hidden '-Dhidden=__attribute__((visibility("hidden")))' \
        -Wno-sign-compare -Wno-parentheses -c "$MUSL/src/math/$name.c" -o "scan/$name.o"
    objects="$objects scan/$name.o"
done
mkdir -p multibyte
sed '/^#include <features.h>/d; /^#include "locale_impl.h"/d' \
    "$MUSL/src/multibyte/internal.h" >multibyte/internal.h
for unit in internal btowc wctob mblen mbrlen mbrtowc mbsinit mbsnrtowcs \
            mbsrtowcs mbstowcs mbtowc wcrtomb wcsnrtombs wcsrtombs wcstombs wctomb; do
    sed 's/static unsigned internal/static _Thread_local unsigned internal/' \
        "$MUSL/src/multibyte/$unit.c" >"multibyte/$unit.c"
    pool_add compile -femulated-tls -Wno-unused-parameter -Wno-sign-compare \
        '-Dhidden=__attribute__((visibility("hidden")))' \
        -c "multibyte/$unit.c" -o "multibyte/$unit.o"
    objects="$objects multibyte/$unit.o"
done
pool_add compile -Wno-sign-compare -Wno-parentheses -c "$MUSL/src/ctype/wcwidth.c" -o wcwidth.o
objects="$objects wcwidth.o"
install -Dm644 "$MUSL/COPYRIGHT" "$DESTDIR/usr/share/licenses/aether-libport/COPYRIGHT-musl"
compile -c "$src/arch/$cpu/jump.S" -o jump.o
pool_drain
"$AETHER_LD" -nostdlib -shared -z defs -z now -z relro --hash-style=sysv \
    -z max-page-size=4096 --build-id=none -soname libport.so.1 \
    -o "$DESTDIR/usr/lib/libport.so.1" $objects -L"$AETHER_SYSROOT/usr/lib" \
    -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1 -lbuiltins
compile -c "$src/entry.c" -o "$DESTDIR/usr/lib/port-entry.o"
compile -Dport_main=main -c "$src/entry.c" -o "$DESTDIR/usr/lib/aether-entry.o"
cp -R "$src/include/." "$DESTDIR/usr/include/aether/port/"
compile -c "$root/sys/libsys/arch/$AETHER_ARCH/start.S" -o "$DESTDIR/usr/lib/port-start.o"
