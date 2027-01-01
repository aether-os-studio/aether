#ifndef AETHER_SQLITE_CTYPE_H
#define AETHER_SQLITE_CTYPE_H
static inline int isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int isspace(int c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}
static inline int isalpha(int c) {
    c |= 32;
    return c >= 'a' && c <= 'z';
}
static inline int isalnum(int c) { return isalpha(c) || isdigit(c); }
static inline int tolower(int c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}
#endif
