#include "scan.h"

int vsscanf(const char *text, const char *format, va_list ap) {
    struct port_scan input = {.text = (const unsigned char *)text};
    return port_scan_input(&input, format, ap);
}

int vfscanf(FILE *file, const char *format, va_list ap) {
    struct port_scan input = {.stream = file};
    return port_scan_input(&input, format, ap);
}

int sscanf(const char *text, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int matches = vsscanf(text, format, ap);
    va_end(ap);
    return matches;
}

int fscanf(FILE *file, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int matches = vfscanf(file, format, ap);
    va_end(ap);
    return matches;
}

int scanf(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int matches = vfscanf(stdin, format, ap);
    va_end(ap);
    return matches;
}
