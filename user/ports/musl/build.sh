. "$recipe/math.sh"

# PipeWire configuration rules use POSIX extended regexps and filename matching.
sed -e '/^#include <features.h>/d' -e '/^#define __NEED_/d' \
    -e 's@#include <bits/alltypes.h>@#include <stddef.h>\ntypedef ptrdiff_t regoff_t;@' \
    "$src/include/regex.h" > "$out/include/regex.h"
cp "$src/include/fnmatch.h" "$out/include/"
mkdir -p regex
cp "$src/src/regex/"*.h regex/
for unit in regcomp regexec regerror tre-mem fnmatch; do
    sed -e '/^#include "locale_impl.h"/d' -e '/^#include <wchar.h>/d' \
        -e '/^#include <wctype.h>/d' -e 's/LCTRANS_CUR(s)/s/' \
        "$src/src/regex/$unit.c" > "regex/$unit.c"
done
sed -i '/^#include <wchar.h>/d; /^#include <wctype.h>/d' regex/tre.h
flags="-I. -I$out/include -include $recipe/ctype.h -Dhidden=__attribute__((visibility(\"hidden\")))"
sources regex/*.c
pool_drain
llvm-ar rcs "$out/lib/libregex.a" $objects
