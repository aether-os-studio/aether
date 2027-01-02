#include "port.h"
#include <wchar.h>
#include <wctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>

static int ascii_alpha(wint_t value) {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

int iswalpha(wint_t value) { return ascii_alpha(value); }
int iswdigit(wint_t value) { return value >= '0' && value <= '9'; }
int iswalnum(wint_t value) { return iswalpha(value) || iswdigit(value); }
int iswlower(wint_t value) { return value >= 'a' && value <= 'z'; }
int iswupper(wint_t value) { return value >= 'A' && value <= 'Z'; }
int iswblank(wint_t value) { return value == ' ' || value == '\t'; }
int iswspace(wint_t value) {
    return value == ' ' || (value >= '\t' && value <= '\r');
}
int iswcntrl(wint_t value) { return value < 0x20 || value == 0x7f; }
int iswprint(wint_t value) { return value >= 0x20 && value != 0x7f; }
int iswgraph(wint_t value) { return iswprint(value) && !iswspace(value); }
int iswpunct(wint_t value) { return iswgraph(value) && !iswalnum(value); }
int iswxdigit(wint_t value) {
    return iswdigit(value) || (value >= 'a' && value <= 'f') ||
           (value >= 'A' && value <= 'F');
}
int iswctype(wint_t value, wctype_t type) {
    (void)type;
    return iswprint(value);
}
wctype_t wctype(const char *name) {
    (void)name;
    return 1;
}
wint_t towlower(wint_t value) {
    return iswupper(value) ? value + ('a' - 'A') : value;
}
wint_t towupper(wint_t value) {
    return iswlower(value) ? value - ('a' - 'A') : value;
}
wint_t towctrans(wint_t value, wctrans_t transform) {
    (void)transform;
    return value;
}
wctrans_t wctrans(const char *name) {
    (void)name;
    return 1;
}

wchar_t *wmemchr(const wchar_t *text, wchar_t value, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (text[i] == value)
            return (wchar_t *)(text + i);
    return NULL;
}

wchar_t *wcspbrk(const wchar_t *text, const wchar_t *accept) {
    for (; *text; ++text)
        for (const wchar_t *cursor = accept; *cursor; ++cursor)
            if (*text == *cursor)
                return (wchar_t *)text;
    return NULL;
}

wchar_t *wcsrchr(const wchar_t *text, wchar_t value) {
    const wchar_t *last = NULL;
    for (; *text; ++text)
        if (*text == value)
            last = text;
    if (value == 0)
        return (wchar_t *)text;
    return (wchar_t *)last;
}

wchar_t *wcsstr(const wchar_t *text, const wchar_t *needle) {
    if (!*needle)
        return (wchar_t *)text;
    for (; *text; ++text) {
        const wchar_t *left = text;
        const wchar_t *right = needle;
        while (*left && *right && *left == *right) {
            ++left;
            ++right;
        }
        if (!*right)
            return (wchar_t *)text;
    }
    return NULL;
}

const wchar_t *wcschr(const wchar_t *text, wchar_t value) {
    for (;;) {
        if (*text == value)
            return text;
        if (!*text)
            return NULL;
        ++text;
    }
}

wchar_t *wcscpy(wchar_t *destination, const wchar_t *source) {
    wchar_t *result = destination;
    while ((*destination++ = *source++))
        ;
    return result;
}

int wmemcmp(const wchar_t *left, const wchar_t *right, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (left[i] != right[i])
            return left[i] < right[i] ? -1 : 1;
    }
    return 0;
}

static unsigned long long parse_wide_unsigned(const wchar_t *text,
                                              wchar_t **end, int base,
                                              int *negative) {
    const wchar_t *cursor = text;
    while (*cursor == L' ' || *cursor == L'\t' || *cursor == L'\n')
        ++cursor;
    *negative = 0;
    if (*cursor == L'+' || *cursor == L'-') {
        *negative = *cursor == L'-';
        ++cursor;
    }
    if (base == 0) {
        base = 10;
        if (cursor[0] == L'0') {
            if (cursor[1] == L'x' || cursor[1] == L'X') {
                base = 16;
                cursor += 2;
            } else {
                base = 8;
            }
        }
    } else if (base == 16 && cursor[0] == L'0' &&
               (cursor[1] == L'x' || cursor[1] == L'X')) {
        cursor += 2;
    }
    const wchar_t *first = cursor;
    unsigned long long value = 0;
    for (;;) {
        unsigned digit;
        if (*cursor >= L'0' && *cursor <= L'9')
            digit = (unsigned)(*cursor - L'0');
        else if (*cursor >= L'a' && *cursor <= L'z')
            digit = (unsigned)(*cursor - L'a') + 10;
        else if (*cursor >= L'A' && *cursor <= L'Z')
            digit = (unsigned)(*cursor - L'A') + 10;
        else
            break;
        if (digit >= (unsigned)base)
            break;
        value = value * (unsigned)base + digit;
        ++cursor;
    }
    if (cursor == first)
        cursor = text;
    if (end)
        *end = (wchar_t *)cursor;
    return value;
}

long wcstol(const wchar_t *text, wchar_t **end, int base) {
    int negative;
    unsigned long long value = parse_wide_unsigned(text, end, base, &negative);
    return negative ? -(long)value : (long)value;
}

unsigned long wcstoul(const wchar_t *text, wchar_t **end, int base) {
    int negative;
    unsigned long long value = parse_wide_unsigned(text, end, base, &negative);
    return negative ? (unsigned long)-(long)value : (unsigned long)value;
}

long long wcstoll(const wchar_t *text, wchar_t **end, int base) {
    int negative;
    unsigned long long value = parse_wide_unsigned(text, end, base, &negative);
    return negative ? -(long long)value : (long long)value;
}

unsigned long long wcstoull(const wchar_t *text, wchar_t **end, int base) {
    int negative;
    unsigned long long value = parse_wide_unsigned(text, end, base, &negative);
    return negative ? (unsigned long long)-(long long)value : value;
}

static double parse_wide_float(const wchar_t *text, wchar_t **end) {
    const wchar_t *cursor = text;
    while (*cursor == L' ' || *cursor == L'\t' || *cursor == L'\n')
        ++cursor;
    const wchar_t *first = cursor;
    int negative = 0;
    if (*cursor == L'+' || *cursor == L'-') {
        negative = *cursor == L'-';
        ++cursor;
    }
    double value = 0;
    int digits = 0;
    while (*cursor >= L'0' && *cursor <= L'9') {
        value = value * 10 + (double)(*cursor - L'0');
        ++cursor;
        ++digits;
    }
    if (*cursor == L'.') {
        double scale = 0.1;
        ++cursor;
        while (*cursor >= L'0' && *cursor <= L'9') {
            value += (double)(*cursor - L'0') * scale;
            scale *= 0.1;
            ++cursor;
            ++digits;
        }
    }
    if (digits == 0)
        cursor = first;
    if (end)
        *end = (wchar_t *)cursor;
    return negative ? -value : value;
}

float wcstof(const wchar_t *text, wchar_t **end) {
    return (float)parse_wide_float(text, end);
}

double wcstod(const wchar_t *text, wchar_t **end) {
    return parse_wide_float(text, end);
}

long double wcstold(const wchar_t *text, wchar_t **end) {
    return (long double)parse_wide_float(text, end);
}

int vswprintf(wchar_t *destination, size_t count, const wchar_t *format,
              va_list arguments) {
    (void)destination;
    (void)count;
    (void)format;
    (void)arguments;
    return -1;
}

int swprintf(wchar_t *destination, size_t count, const wchar_t *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vswprintf(destination, count, format, arguments);
    va_end(arguments);
    return result;
}

wint_t getwc(FILE *stream) {
    int value = fgetc(stream);
    return value == EOF ? WEOF : (wint_t)(unsigned char)value;
}

wint_t getwchar(void) { return getwc(stdin); }

wint_t ungetwc(wint_t value, FILE *stream) {
    return ungetc((int)value, stream) == EOF ? WEOF : value;
}

wint_t fputwc(wint_t value, FILE *stream) {
    return fputc((int)value, stream) == EOF ? WEOF : value;
}

wint_t putwchar(wint_t value) { return fputwc(value, stdout); }

void *wmemmove(wchar_t *destination, const wchar_t *source, size_t count) {
    return memmove(destination, source, count * sizeof(*destination));
}
