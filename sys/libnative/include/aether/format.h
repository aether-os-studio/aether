#ifndef AETHER_FORMAT_H
#define AETHER_FORMAT_H

#include <stdarg.h>
#include <stddef.h>

int uvsnprintf(char *buffer, size_t size, const char *format,
               va_list arguments);
int usnprintf(char *buffer, size_t size, const char *format, ...);

#endif
