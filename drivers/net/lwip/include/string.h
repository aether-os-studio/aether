#ifndef AETHER_LWIP_STRING_H
#define AETHER_LWIP_STRING_H
#include <aether/string.h>
void *memmove(void *destination, const void *source, size_t length);
int strcmp(const char *left, const char *right);
int strncmp(const char *left, const char *right, size_t length);
#endif
