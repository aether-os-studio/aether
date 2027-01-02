#pragma once
#include <aether/string.h>
char *strcpy(char *, const char *);
char *strncpy(char *, const char *, size_t);
char *stpcpy(char *, const char *);
char *stpncpy(char *, const char *, size_t);
char *strdup(const char *);
char *strndup(const char *, size_t);
char *strcat(char *, const char *);
char *strncat(char *, const char *, size_t);
char *strchr(const char *, int);
char *strchrnul(const char *, int);
char *strrchr(const char *, int);
char *strstr(const char *, const char *);
char *strpbrk(const char *, const char *);
char *strsep(char **, const char *);
char *strtok(char *, const char *);
char *strtok_r(char *, const char *, char **);
int ffs(int);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
int strcasecmp(const char *, const char *);
int strncasecmp(const char *, const char *, size_t);
int strcoll(const char *, const char *);
size_t strxfrm(char *, const char *, size_t);
size_t strspn(const char *, const char *);
size_t strcspn(const char *, const char *);
void *memchr(const void *, int, size_t);
void *mempcpy(void *, const void *, size_t);
char *strerror(int);
int strerror_r(int, char *, size_t);
char *strsignal(int);
static inline void explicit_bzero(void *pointer, size_t length) {
    volatile unsigned char *bytes = (volatile unsigned char *)pointer;
    while (length--)
        *bytes++ = 0;
}
