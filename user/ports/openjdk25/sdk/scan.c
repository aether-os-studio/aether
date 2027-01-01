#include "shgetc.h"

int vsscanf(const char *restrict text, const char *restrict format,
            va_list ap) {
    struct aether_scan input = {.text = (const unsigned char *)text};
    return aether_scan_input(&input, format, ap);
}

int sscanf(const char *restrict text, const char *restrict format, ...) {
    va_list ap;
    va_start(ap, format);
    int result = vsscanf(text, format, ap);
    va_end(ap);
    return result;
}

int vfscanf(FILE *restrict file, const char *restrict format, va_list ap) {
    struct aether_scan input = {.stream = file};
    return aether_scan_input(&input, format, ap);
}

int fscanf(FILE *restrict file, const char *restrict format, ...) {
    va_list ap;
    va_start(ap, format);
    int result = vfscanf(file, format, ap);
    va_end(ap);
    return result;
}

int scanf(const char *restrict format, ...) {
    va_list ap;
    va_start(ap, format);
    int result = vfscanf(stdin, format, ap);
    va_end(ap);
    return result;
}
