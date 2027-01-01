#!/bin/sh
# Stage ISO C and C++ headers for the native x86-64 cross compiler.
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: sh $0 <musl-source> <libcxx-source> <sdk-directory>" >&2
    exit 2
fi

recipe=$(cd "$(dirname "$0")" && pwd)
musl=$(realpath "$1")
libcxx=$(realpath "$2")
sdk=$(realpath -m "$3")
c_headers="$sdk/include"
cxx_headers="$sdk/include/c++/v1"
mkdir -p "$c_headers/bits" "$cxx_headers"

# These headers describe the x86-64 C data model. The SDK supplies no
# POSIX headers, libc objects, or system call wrapper from musl.
for header in alloca assert ctype elf errno fenv inttypes limits locale math setjmp \
              signal stdio stdlib string time wchar wctype; do
    cp "$musl/include/$header.h" "$c_headers/"
done
# FILE and descriptor tables belong to a single runtime. Keep the native
# stream ABI private when a JNI module brings its own C library (libport).
{
    echo "#pragma once"
    for name in stdin stdout stderr fopen freopen fclose feof ferror fflush clearerr \
                fseek ftell rewind fgetpos fsetpos fread fwrite fgetc getc ungetc fputc \
                putc fgets fputs fprintf vfprintf fscanf vfscanf setbuf setvbuf tmpfile; do
        echo "#pragma redefine_extname $name aether_c_$name"
    done
} > "$c_headers/aether-stream-names.h"
sed -i '/^#define _STDIO_H/a #include "aether-stream-names.h"' "$c_headers/stdio.h"
sed -i '/^char \*strerror (int);/a\
char *strdup(const char *);\
char *strndup(const char *, size_t);\
int strcasecmp(const char *, const char *);\
int strncasecmp(const char *, const char *, size_t);' "$c_headers/string.h"
for header in errno fenv limits setjmp signal stdint; do
    for arch in generic x86_64; do
        if [ -f "$musl/arch/$arch/bits/$header.h" ]; then
            cp "$musl/arch/$arch/bits/$header.h" "$c_headers/bits/"
        fi
    done
done
sed -f "$musl/tools/mkalltypes.sed" "$musl/arch/x86_64/bits/alltypes.h.in" \
    "$musl/include/alltypes.h.in" > "$c_headers/bits/alltypes.h"
sed '/^#if !defined(_POSIX_SOURCE)/,/^#endif/d' "$musl/include/features.h" \
    > "$c_headers/features.h"
cp "$recipe/sdk/aether-c.h" "$recipe/sdk/strings.h" "$c_headers/"

cp -R "$libcxx/include/." "$cxx_headers/"
cp "$libcxx/vendor/llvm/default_assertion_handler.in" "$cxx_headers/__assertion_handler"
sed -e 's/^#cmakedefine01 _LIBCPP_HAS_WIDE_CHARACTERS$/#define _LIBCPP_HAS_WIDE_CHARACTERS 1/' \
    -e 's/^#cmakedefine01 \(.*\)/#define \1 0/' \
    -e 's/^#cmakedefine _LIBCPP_ABI_VERSION .*/#define _LIBCPP_ABI_VERSION 1/' \
    -e 's/^#cmakedefine _LIBCPP_ABI_NAMESPACE .*/#define _LIBCPP_ABI_NAMESPACE __1/' \
    -e 's/^#cmakedefine _LIBCPP_PSTL_BACKEND_SERIAL.*/#define _LIBCPP_PSTL_BACKEND_SERIAL/' \
    -e 's/^#cmakedefine _LIBCPP_HARDENING_MODE_DEFAULT .*/#define _LIBCPP_HARDENING_MODE_DEFAULT _LIBCPP_HARDENING_MODE_NONE/' \
    -e '/^#cmakedefine/d; /^@_LIBCPP_/d' "$libcxx/include/__config_site.in" \
    > "$cxx_headers/__config_site"

mkdir -p "$sdk/share/licenses"
cp "$musl/COPYRIGHT" "$sdk/share/licenses/musl.txt"
cp "$libcxx/LICENSE.TXT" "$sdk/share/licenses/libcxx.txt"
