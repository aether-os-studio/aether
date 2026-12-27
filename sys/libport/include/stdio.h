#pragma once
#include <stdarg.h>
#include <sys/types.h>
#include <aether/format.h>
#define EOF (-1)
#define BUFSIZ 4096
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define snprintf usnprintf
#define vsnprintf uvsnprintf
#define _IONBF 0
#define _IOLBF 1
#define _IOFBF 2
typedef struct port_stream {
    int fd;
    int pushback;
    int error, eof;
    uint8_t *buffer;
    size_t position, length, capacity;
    int mode;
    unsigned borrowed, writing;
    struct port_stream *next;
} FILE;
extern FILE *stdin, *stdout, *stderr;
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
FILE *fdopen(int, const char *);
int fclose(FILE *);
int fflush(FILE *);
int feof(FILE *);
int ferror(FILE *);
void clearerr(FILE *);
int fileno(FILE *);
int fseek(FILE *, long, int);
long ftell(FILE *);
void rewind(FILE *);
void perror(const char *);
int remove(const char *);
int rename(const char *, const char *);
#define putc fputc
#define getc fgetc
int setvbuf(FILE *, char *, int, size_t);
int fpurge(FILE *);
