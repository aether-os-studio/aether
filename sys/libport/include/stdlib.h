#pragma once
#include <stddef.h>
#include <stdint.h>
#include <alloca.h>
#include <aether/umalloc.h>
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RAND_MAX 2147483647
#define malloc umalloc
#define calloc ucalloc
#define realloc urealloc
#define free ufree
_Noreturn void exit(int);
_Noreturn void abort(void);
int atexit(void (*)(void));
long strtol(const char *, char **, int);
unsigned long strtoul(const char *, char **, int);
long long strtoll(const char *, char **, int);
unsigned long long strtoull(const char *, char **, int);
intmax_t strtoimax(const char *, char **, int);
uintmax_t strtoumax(const char *, char **, int);
double strtod(const char *, char **);
int atoi(const char *);
long atol(const char *);
int abs(int);
char *getenv(const char *);
int setenv(const char *, const char *, int);
int unsetenv(const char *);
int putenv(char *);
void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
void *bsearch(const void *, const void *, size_t, size_t,
              int (*)(const void *, const void *));
#define MB_CUR_MAX 1
int rand(void);
void srand(unsigned);
int mkstemp(char *);
char *mkdtemp(char *);
