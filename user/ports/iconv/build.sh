# iconv always needs UTF-8 conversion regardless of the calling thread's locale.
mkdir -p multibyte
sed -e '/^#include <features.h>/d' -e '/^#define __NEED_/d' \
    -e 's@#include <bits/alltypes.h>@#include <stddef.h>@' \
    "$src/include/iconv.h" > "$out/include/iconv.h"
sed -e '/^#include <features.h>/d' -e '/^#include "locale_impl.h"/d' \
    "$src/src/multibyte/internal.h" > multibyte/internal.h
for unit in internal mbrtowc wcrtomb; do
    cp "$src/src/multibyte/$unit.c" "multibyte/$unit.c"
done
sed -e '/^#include "locale_impl.h"/d' \
    -e '/locale_t \*ploc =/d' -e '/\*ploc = /d' \
    -e 's/^#define wctomb_utf8 wctomb$/#define wctomb_utf8(bytes, wc) wcrtomb(bytes, wc, NULL)/' \
    "$src/src/locale/iconv.c" > iconv.c
flags="-I$out/include -I$src/src/locale -Dhidden=__attribute__((visibility(\"hidden\")))"
cat > utf8.h <<'HEADER'
#include <stdlib.h>
#include <wchar.h>
#undef MB_CUR_MAX
#define MB_CUR_MAX 4
#define mbrtowc iconv_mbrtowc_utf8
#define wcrtomb iconv_wcrtomb_utf8
__attribute__((visibility("hidden"))) size_t mbrtowc(wchar_t *, const char *, size_t, mbstate_t *);
__attribute__((visibility("hidden"))) size_t wcrtomb(char *, wchar_t, mbstate_t *);
HEADER
flags="$flags -include $build/utf8.h"
sources iconv.c "$src/src/locale/iconv_close.c" multibyte/internal.c multibyte/mbrtowc.c multibyte/wcrtomb.c
shared libiconv.so.1
ln -sf libiconv.so.1 "$out/lib/libiconv.so"
license COPYRIGHT
