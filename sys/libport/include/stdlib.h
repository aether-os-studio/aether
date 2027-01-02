#pragma once
#include <stddef.h>
#include <stdint.h>
#include <alloca.h>
#include <aether/umalloc.h>
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RAND_MAX 2147483647
void *malloc(size_t);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void free(void *);
int system(const char *);
_Noreturn void exit(int);
_Noreturn void abort(void);
int atexit(void (*)(void));
long strtol(const char *, char **, int);
unsigned long strtoul(const char *, char **, int);
long long strtoll(const char *, char **, int);
unsigned long long strtoull(const char *, char **, int);
intmax_t strtoimax(const char *, char **, int);
uintmax_t strtoumax(const char *, char **, int);
float strtof(const char *, char **);
double strtod(const char *, char **);
long double strtold(const char *, char **);
void *aligned_alloc(size_t, size_t);
int posix_memalign(void **, size_t, size_t);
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
size_t __port_mb_cur_max(void);
#define MB_CUR_MAX (__port_mb_cur_max())
int mblen(const char *, size_t);
int mbtowc(wchar_t *, const char *, size_t);
int wctomb(char *, wchar_t);
size_t mbstowcs(wchar_t *, const char *, size_t);
size_t wcstombs(char *, const wchar_t *, size_t);
int rand(void);
void srand(unsigned);
int mkstemp(char *);
int mkstemps(char *, int);
int mkostemp(char *, int);
char *mkdtemp(char *);
static inline long labs(long n) { return n < 0 ? -n : n; }
static inline long long llabs(long long n) { return n < 0 ? -n : n; }
static inline double atof(const char *s) { return strtod(s, NULL); }
static inline long random(void) { return rand(); }
static inline void srandom(unsigned seed) { srand(seed); }
unsigned arc4random(void);
void arc4random_buf(void *, size_t);
char *realpath(const char *, char *);
typedef struct {
    int quot, rem;
} div_t;
typedef struct {
    long quot, rem;
} ldiv_t;
typedef struct {
    long long quot, rem;
} lldiv_t;
static inline div_t div(int x, int y) {
    div_t result = {x / y, x % y};
    return result;
}
static inline ldiv_t ldiv(long x, long y) {
    ldiv_t result = {x / y, x % y};
    return result;
}
static inline lldiv_t lldiv(long long x, long long y) {
    lldiv_t result = {x / y, x % y};
    return result;
}
static inline long long atoll(const char *s) { return strtoll(s, NULL, 10); }
