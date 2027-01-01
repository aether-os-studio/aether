#!/bin/sh
# Build the native target C runtime and entry objects.
set -eu

if [ "$#" -ne 4 ]; then
    echo "usage: sh $0 <musl-source> <libcxx-source> <aether-sysroot> <sdk-directory>" >&2
    exit 2
fi

recipe=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$recipe/../../.." && pwd)
musl=$(realpath "$1")
libcxx=$(realpath "$2")
sysroot=$(realpath "$3")
sdk=$(realpath "$4")
objects="$sdk/obj"
support="$objects/portable"
mkdir -p "$objects" "$support" "$sdk/lib"

compile() {
    clang --target=x86_64-none-elf -std=c17 -O2 -g -fPIC -ffreestanding -femulated-tls \
        -fno-stack-protector -mno-red-zone -ffunction-sections -fdata-sections \
        -isystem "$sdk/include" -isystem "$sysroot/usr/include" -include aether-stream-names.h "$@"
}

cp "$musl/include/alloca.h" "$musl/include/strings.h" \
   "$musl/src/internal/atomic.h" "$musl/arch/x86_64/atomic_arch.h" \
   "$musl/src/internal/libm.h" "$musl/arch/generic/fp_arch.h" "$support/"
sed -e 's/port_scan/aether_scan/g' \
    -e '/^#include <stdio.h>/a\#include <stdarg.h>\n#include <stddef.h>' \
    "$root/sys/libport/scan.h" > "$support/shgetc.h"
cp "$musl/include/langinfo.h" "$musl/include/nl_types.h" "$support/"
cp "$musl/src/errno/__strerror.h" "$support/"
cp "$musl/src/time/time_impl.h" "$support/"
printf '#include <langinfo.h>\n#define CURRENT_LOCALE ((locale_t)0)\n#define C_LOCALE ((locale_t)0)\nchar *__nl_langinfo_l(nl_item, locale_t);\n' \
    > "$support/locale_impl.h"

portable() {
    unit=$1
    shift
    compile -I"$support" -I"$musl/src/include" -D_POSIX_C_SOURCE=200809L \
        -include "$musl/src/include/features.h" \
        "$@" -c "$musl/src/$unit.c" -o "$objects/${unit##*/}.o"
}

set --
for unit in runtime library stdio path cxxabi scan network; do
    compile -I"$support" -I"$root/user/ports/native-net" -Wall -Wextra -Werror \
        -c "$recipe/sdk/$unit.c" -o "$objects/$unit.o"
    set -- "$@" "$objects/$unit.o"
done
compile -Wall -Wextra -Werror -c "$root/user/ports/native-net/net.c" -o "$objects/native-net.o"
set -- "$@" "$objects/native-net.o"
for unit in setjmp longjmp; do
    clang --target=x86_64-none-elf -fPIC -c \
        "$musl/src/setjmp/x86_64/$unit.s" -o "$objects/$unit.o"
    set -- "$@" "$objects/$unit.o"
done
for unit in ctype/isalnum ctype/isalpha ctype/isblank ctype/iscntrl \
            ctype/isdigit ctype/isgraph ctype/islower ctype/isprint ctype/ispunct \
            ctype/isspace ctype/isupper ctype/isxdigit ctype/tolower ctype/toupper \
            stdlib/abs stdlib/labs stdlib/llabs stdlib/atof stdlib/atoi stdlib/atol stdlib/atoll \
            stdlib/bsearch stdlib/qsort \
            string/memchr string/memrchr string/strcat string/strchr string/strchrnul \
            string/strcmp string/strcpy string/strcspn string/strdup string/strndup \
            string/strncat string/strncmp string/strncpy string/strncasecmp \
            string/strcasecmp string/strpbrk string/strrchr string/strspn \
            string/strstr string/strtok string/strtok_r string/stpcpy string/stpncpy \
            stdlib/qsort_nr string/wcslen math/fabsl math/scalbn math/scalbnl \
            math/fmodl math/copysignl math/__fpclassifyl \
            time/__secs_to_tm time/__tm_to_secs \
            time/__month_to_secs time/__year_to_secs; do
    portable "$unit"
    set -- "$@" "$objects/${unit##*/}.o"
done
for unit in stdio/vfscanf internal/intscan internal/floatscan stdlib/strtol stdlib/strtod; do
    name=${unit##*/}
    sed -e '/^#include "stdio_impl.h"/d; /^#include "intscan.h"/d; /^#include "floatscan.h"/d' \
        -e '/FLOCK(f);/d; /FUNLOCK(f);/d; /if (!f->rpos)/d' \
        -e '/^weak_alias(vfscanf,/d' \
        -e 's/\<FILE\>/struct aether_scan/g; s/^int vfscanf(/int aether_scan_input(/' \
        -e 's/\<off_t\>/ptrdiff_t/g' "$musl/src/$unit.c" > "$support/$name.c"
    compile -I"$support" -I"$musl/src/include" -D_POSIX_C_SOURCE=200809L \
        -include "$musl/src/include/features.h" -c "$support/$name.c" -o "$objects/$name.o"
    set -- "$@" "$objects/$name.o"
done
sed '/^#include "locale_impl.h"/d' "$musl/src/multibyte/internal.h" > "$support/internal.h"
for unit in internal mbrtowc mbrlen mbsinit mbsrtowcs mbstowcs wcrtomb wcsrtombs wcstombs; do
    sed 's/static unsigned internal/static _Thread_local unsigned internal/' \
        "$musl/src/multibyte/$unit.c" > "$support/utf8-$unit.c"
    compile -femulated-tls -I"$support" -I"$musl/src/include" \
        -include "$musl/src/include/features.h" -c "$support/utf8-$unit.c" \
        -o "$objects/utf8-$unit.o"
    set -- "$@" "$objects/utf8-$unit.o"
done

sed -e 's/return loc->cat\[LC_CTYPE\].*;/return "UTF-8";/' \
    -e 's/return loc->cat\[cat\].*;/return "C.UTF-8";/' \
    -e '/if (cat != LC_NUMERIC.*LCTRANS/d' \
    "$musl/src/locale/langinfo.c" > "$support/langinfo.c"
for unit in strftime asctime_r; do
    cp "$musl/src/time/$unit.c" "$support/"
done
for unit in langinfo strftime asctime_r; do
    compile -I"$support" -I"$musl/src/time" -I"$musl/src/include" \
        -D_POSIX_C_SOURCE=200809L -include "$musl/src/include/features.h" \
        -c "$support/$unit.c" -o "$objects/$unit.o"
    set -- "$@" "$objects/$unit.o"
done

for unit in new new_handler new_helpers verbose_abort; do
    clang++ --target=x86_64-none-elf -std=c++20 -O2 -g -fPIC -ffreestanding \
        -fno-stack-protector -mno-red-zone -fno-rtti -fno-exceptions \
        -D_LIBCPP_BUILDING_LIBRARY \
        -isystem "$sdk/include/c++/v1" -isystem "$sdk/include" \
        -c "$libcxx/src/$unit.cpp" -o "$objects/$unit.o"
    set -- "$@" "$objects/$unit.o"
done

ld.lld -shared -z defs -z now -z relro -z max-page-size=4096 --hash-style=sysv \
    -soname libaether-c.so.1 -o "$sdk/lib/libaether-c.so.1" "$@" \
    -L"$sdk/lib" -L"$sysroot/usr/lib" -l:libdevice.so.1 -l:libnative.so.1 -l:libsys.so.1 -lm -lbuiltins
compile -c "$recipe/sdk/entry.c" -o "$sdk/lib/entry.o"
compile -c "$recipe/sdk/module.c" -o "$sdk/lib/module.o"
compile -c "$root/sys/libsys/arch/x86_64/start.S" -o "$sdk/lib/start.o"
