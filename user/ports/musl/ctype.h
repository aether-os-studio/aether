/* musl's regexp internals use wide character classes, even in the C locale. */
#include <ctype.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>
#ifndef RE_DUP_MAX
#define RE_DUP_MAX 255
#endif
typedef unsigned int wint_t;
#define CHARCLASS_NAME_MAX (sizeof("xdigit") - 1)
typedef int (*wctype_t)(int);
static inline wctype_t wctype(const char *name) {
#define CLASS(n)                                                               \
    if (!strcmp(name, #n))                                                     \
    return is##n
    CLASS(alnum);
    CLASS(alpha);
    CLASS(blank);
    CLASS(cntrl);
    CLASS(digit);
    CLASS(graph);
    CLASS(lower);
    CLASS(print);
    CLASS(punct);
    CLASS(space);
    CLASS(upper);
    CLASS(xdigit);
#undef CLASS
    return NULL;
}
static inline int iswctype(int c, wctype_t check) { return check && check(c); }
static inline int mbtowc(wchar_t *wc, const char *s, size_t n) {
    if (!s)
        return 0;
    if (!n)
        return -1;
    if (wc)
        *wc = (unsigned char)*s;
    return *s != 0;
}
#define iswalnum isalnum
#define iswalpha isalpha
#define iswblank isblank
#define iswcntrl iscntrl
#define iswdigit isdigit
#define iswgraph isgraph
#define iswlower islower
#define iswprint isprint
#define iswpunct ispunct
#define iswspace isspace
#define iswupper isupper
#define iswxdigit isxdigit
#define towupper toupper
#define towlower tolower
