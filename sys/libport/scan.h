#pragma once
#include <stdio.h>

/* musl's numeric and formatted input parsers share one lookahead cursor.
 * A stream needs one byte of pushback. strto* can also backtrack across a
 * partially matched exponent or prefix, directly in the source string. */
struct port_scan {
    FILE *stream;
    const unsigned char *text;
    size_t count, width;
    int last;
    int number;
};

static inline void shlim(struct port_scan *s, size_t width) {
    s->count = 0;
    s->width = width;
    s->last = EOF;
}

static inline size_t shcnt(const struct port_scan *s) { return s->count; }

static inline int shgetc(struct port_scan *s) {
    if (s->width && s->count >= s->width)
        return s->last = EOF;
    if (s->stream)
        s->last = fgetc(s->stream);
    else if (!s->number && !*s->text)
        return s->last = EOF;
    else
        s->last = *s->text++;
    if (s->last != EOF)
        ++s->count;
    return s->last;
}

static inline void shunget(struct port_scan *s) {
    if (s->last == EOF || !s->count)
        return;
    if (s->stream) {
        ungetc(s->last, s->stream);
        s->last = EOF;
    } else {
        --s->text;
    }
    --s->count;
}

static inline void sh_fromstring(struct port_scan *s, const char *text) {
    *s = (struct port_scan){.text = (const unsigned char *)text, .number = 1};
}

__attribute__((visibility("hidden"))) unsigned long long
__intscan(struct port_scan *, unsigned, int, unsigned long long);
__attribute__((visibility("hidden"))) long double
__floatscan(struct port_scan *, int, int);
__attribute__((visibility("hidden"))) int
port_scan_input(struct port_scan *, const char *, va_list);
