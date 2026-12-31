static inline float strtof_l(const char *s, char **e, locale_t) {
    return strtof(s, e);
}
static inline double strtod_l(const char *s, char **e, locale_t) {
    return strtod(s, e);
}
static inline long double strtold_l(const char *s, char **e, locale_t) {
    return strtold(s, e);
}
static inline int isdigit_l(int c, locale_t) { return isdigit(c); }
static inline int isxdigit_l(int c, locale_t) { return isxdigit(c); }
static inline int tolower_l(int c, locale_t) { return tolower(c); }
static inline int toupper_l(int c, locale_t) { return toupper(c); }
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
