#pragma once
#include <stdarg.h>
#include <sys/types.h>
#include <aether/format.h>
#define EOF (-1)
#define BUFSIZ 4096
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
int snprintf(char *, size_t, const char *, ...) __asm__("usnprintf");
int vsnprintf(char *, size_t, const char *, va_list) __asm__("uvsnprintf");
#define _IONBF 0
#define _IOLBF 1
#define _IOFBF 2
typedef struct {
    ssize_t (*read)(void *, char *, size_t);
    ssize_t (*write)(void *, const char *, size_t);
    int (*seek)(void *, off_t *, int);
    int (*close)(void *);
} cookie_io_functions_t;
typedef struct port_stream {
    int fd;
    int pushback;
    int error, eof;
    uint8_t *buffer;
    size_t position, length, capacity;
    int mode;
    unsigned borrowed, writing;
    cookie_io_functions_t ops;
    void *cookie;
    char **memory;
    size_t *size;
    struct port_stream *next;
} FILE;
extern FILE *stdin, *stdout, *stderr;
int scanf(const char *, ...);
int fscanf(FILE *, const char *, ...);
int vfscanf(FILE *, const char *, va_list);
int sscanf(const char *, const char *, ...);
int vsscanf(const char *, const char *, va_list);
int printf(const char *, ...);
int vprintf(const char *, va_list);
int sprintf(char *, const char *, ...);
int vsprintf(char *, const char *, va_list);
int asprintf(char **, const char *, ...);
int vasprintf(char **, const char *, va_list);
int fprintf(FILE *, const char *, ...);
int vfprintf(FILE *, const char *, va_list);
int fputc(int, FILE *);
int fputs(const char *, FILE *);
int putchar(int);
int puts(const char *);
int getchar(void);
int fgetc(FILE *);
int ungetc(int, FILE *);
char *fgets(char *, int, FILE *);
ssize_t getline(char **, size_t *, FILE *);
size_t fread(void *, size_t, size_t, FILE *);
size_t fwrite(const void *, size_t, size_t, FILE *);
FILE *fopen(const char *, const char *);
FILE *fopencookie(void *, const char *, cookie_io_functions_t);
FILE *open_memstream(char **, size_t *);
FILE *fdopen(int, const char *);
FILE *tmpfile(void);
int fclose(FILE *);
int fflush(FILE *);
int feof(FILE *);
int ferror(FILE *);
void clearerr(FILE *);
int fileno(FILE *);
int fseek(FILE *, long, int);
int fseeko(FILE *, off_t, int);
off_t ftello(FILE *);
long ftell(FILE *);
void rewind(FILE *);
void perror(const char *);
int remove(const char *);
int rename(const char *, const char *);
int putc(int, FILE *) __asm__("fputc");
int getc(FILE *) __asm__("fgetc");
int setvbuf(FILE *, char *, int, size_t);
int fpurge(FILE *);
static inline void setbuf(FILE *file, char *buf) {
    (void)setvbuf(file, buf, buf ? _IOFBF : _IONBF, buf ? BUFSIZ : 0);
}
static inline void setlinebuf(FILE *file) {
    (void)setvbuf(file, NULL, _IOLBF, 0);
}
