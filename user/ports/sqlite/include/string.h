#ifndef AETHER_SQLITE_STRING_H
#define AETHER_SQLITE_STRING_H
#include <aether/string.h>

int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strchr(const char *, int);
char *strrchr(const char *, int);
size_t strspn(const char *, const char *);
size_t strcspn(const char *, const char *);
void *memchr(const void *, int, size_t);
#endif
