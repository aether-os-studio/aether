# Portable libm implementations, without a second libc or its startup code.
cp "$src/src/internal/libm.h" "$src/arch/generic/fp_arch.h" .
cp "$src/include/fenv.h" .
cp "$src/include/features.h" .
mkdir -p bits
cp "$src/arch/$AETHER_ARCH/bits/fenv.h" bits/
mkdir -p "$out/include/bits"
cp fenv.h "$out/include/"
cp bits/fenv.h "$out/include/bits/"
flags="-I. -Dhidden=__attribute__((visibility(\"hidden\"))) -ffp-contract=off -Dweak_alias(x,y)="
for func in fabs ceil floor trunc round lround llround rint lrint llrint nearbyint \
            sqrt cbrt hypot remquo remainder fmod copysign sin cos tan asin acos atan atan2 \
            sincos sinh cosh tanh __expo2 pow exp exp2 expm1 log log10 log2 log1p \
            scalbn ldexp frexp modf fmin fmax __fpclassify __signbit \
            __math_divzero __math_invalid __math_oflow __math_uflow __math_xflow \
            __rem_pio2; do
    sources "$src/src/math/$func.c" "$src/src/math/${func}f.c"
done
for func in __rem_pio2_large __sin __cos __tan __sindf __cosdf __tandf; do
    sources "$src/src/math/$func.c"
done
cp "$src/src/internal/atomic.h" "$src/arch/$AETHER_ARCH/atomic_arch.h" .
sources "$src/src/math/$AETHER_ARCH/fma.c" "$src/src/math/$AETHER_ARCH/fmaf.c"
sources "$src/src/fenv/"fe[ghstu]*.c "$src/src/fenv/$AETHER_ARCH/"fenv.[sS]
sources "$src/src/math/"*_data.c
shared libm.so.1
ln -sf libm.so.1 "$out/lib/libm.so"
license COPYRIGHT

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
