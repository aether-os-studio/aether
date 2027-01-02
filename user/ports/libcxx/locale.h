#include <wchar.h>
#include <wctype.h>

#ifndef AETHER_CXX_WIDE_LOCALE_DECLS
#define AETHER_CXX_WIDE_LOCALE_DECLS
typedef unsigned wint_t;
size_t wcslen(const wchar_t *);
int iswctype(wint_t, unsigned long);
int iswspace(wint_t);
int iswprint(wint_t);
int iswcntrl(wint_t);
int iswupper(wint_t);
int iswlower(wint_t);
int iswalpha(wint_t);
int iswblank(wint_t);
int iswdigit(wint_t);
int iswpunct(wint_t);
int iswxdigit(wint_t);
wint_t towupper(wint_t);
wint_t towlower(wint_t);
#endif

static inline float strtof_l(const char *s, char **e, locale_t) {
    return strtof(s, e);
}
static inline double strtod_l(const char *s, char **e, locale_t) {
    return strtod(s, e);
}
static inline long double strtold_l(const char *s, char **e, locale_t) {
    return strtold(s, e);
}
static inline int isdigit_l(int c, locale_t) { return (isdigit)(c); }
static inline int isxdigit_l(int c, locale_t) { return (isxdigit)(c); }
static inline int tolower_l(int c, locale_t) { return (tolower)(c); }
static inline int toupper_l(int c, locale_t) { return (toupper)(c); }
static inline int strcoll_l(const char *a, const char *b, locale_t) {
    return strcoll(a, b);
}
static inline size_t strxfrm_l(char *a, const char *b, size_t n, locale_t) {
    size_t len = strlen(b);
    if (n)
        memcpy(a, b, n > len ? len + 1 : n);
    return len;
}
static inline size_t strftime_l(char *s, size_t n, const char *f,
                                const struct tm *t, locale_t) {
    return strftime(s, n, f, t);
}
static inline int wcscoll_l(const wchar_t *a, const wchar_t *b, locale_t) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b ? 0 : (*a < *b ? -1 : 1);
}
static inline size_t wcsxfrm_l(wchar_t *a, const wchar_t *b, size_t n,
                               locale_t) {
    size_t length = wcslen(b);
    if (n) {
        size_t copy = length < n - 1 ? length : n - 1;
        memcpy(a, b, copy * sizeof(*a));
        a[copy] = 0;
    }
    return length;
}
typedef unsigned long aether_wctype_t;
static inline int iswctype_l(wint_t c, aether_wctype_t type, locale_t) {
    return iswctype(c, type);
}
static inline int iswspace_l(wint_t c, locale_t) { return iswspace(c); }
static inline int iswprint_l(wint_t c, locale_t) { return iswprint(c); }
static inline int iswcntrl_l(wint_t c, locale_t) { return iswcntrl(c); }
static inline int iswupper_l(wint_t c, locale_t) { return iswupper(c); }
static inline int iswlower_l(wint_t c, locale_t) { return iswlower(c); }
static inline int iswalpha_l(wint_t c, locale_t) { return iswalpha(c); }
static inline int iswblank_l(wint_t c, locale_t) { return iswblank(c); }
static inline int iswdigit_l(wint_t c, locale_t) { return iswdigit(c); }
static inline int iswpunct_l(wint_t c, locale_t) { return iswpunct(c); }
static inline int iswxdigit_l(wint_t c, locale_t) { return iswxdigit(c); }
static inline wint_t towupper_l(wint_t c, locale_t) { return towupper(c); }
static inline wint_t towlower_l(wint_t c, locale_t) { return towlower(c); }
