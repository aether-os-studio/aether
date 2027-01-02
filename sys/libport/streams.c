#include "port.h"
#include <stdio.h>
#include <limits.h>
#include <sys/param.h>

static FILE standard[] = {{.fd = 0, .pushback = EOF},
                          {.fd = 1, .pushback = EOF},
                          {.fd = 2, .pushback = EOF}};
FILE *stdin = &standard[0], *stdout = &standard[1], *stderr = &standard[2];

static FILE *streams;

int fileno(FILE *file) { return file->fd; }
int feof(FILE *file) { return file->eof; }
int ferror(FILE *file) { return file->error; }
void clearerr(FILE *file) { file->eof = file->error = 0; }
static size_t send_bytes(FILE *file, const uint8_t *data, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t result =
            file->ops.write
                ? file->ops.write(file->cookie, (const char *)data + done,
                                  size - done)
                : write(file->fd, data + done, size - done);
        if (result <= 0) {
            file->error = result < 0 ? errno : EIO;
            break;
        }
        done += (size_t)result;
    }
    return done;
}

static off_t seek_stream(FILE *file, off_t offset, int whence) {
    if (file->ops.seek)
        return file->ops.seek(file->cookie, &offset, whence) ? -1 : offset;
    return lseek(file->fd, offset, whence);
}

int fflush(FILE *file) {
    if (!file) {
        int status = 0;
        for (size_t i = 0; i < sizeof(standard) / sizeof(*standard); ++i)
            if (standard[i].writing && fflush(&standard[i]))
                status = EOF;
        for (FILE *f = streams; f; f = f->next)
            if (f->writing && fflush(f))
                status = EOF;
        return status;
    }
    if (file->memory) {
        *file->memory = (char *)file->buffer;
        *file->size =
            file->position < file->length ? file->position : file->length;
        return 0;
    }
    if (file->writing) {
        size_t sent = send_bytes(file, file->buffer, file->length);
        if (sent < file->length) {
            file->length -= sent;
            memmove(file->buffer, file->buffer + sent, file->length);
            return EOF;
        }
    } else {
        size_t unread = file->length - file->position + (file->pushback != EOF);
        if (unread && seek_stream(file, -(off_t)unread, SEEK_CUR) < 0)
            return EOF;
    }
    file->position = file->length = file->writing = 0;
    file->pushback = EOF;
    return 0;
}

int fpurge(FILE *file) {
    file->length = file->position = file->writing = 0;
    file->pushback = EOF;
    return 0;
}

int setvbuf(FILE *file, char *buffer, int mode, size_t size) {
    if (file->memory)
        return port_error(EINVAL);
    if (mode != _IONBF && mode != _IOLBF && mode != _IOFBF)
        return port_error(EINVAL);
    if (fflush(file))
        return -1;
    if (!file->borrowed)
        free(file->buffer);
    file->mode = mode;
    file->capacity = mode == _IONBF ? 1 : size ? size : BUFSIZ;
    file->borrowed = mode != _IONBF && buffer != NULL && size != 0;
    file->buffer = file->borrowed ? (uint8_t *)buffer : NULL;
    return 0;
}

static int ensure_buffer(FILE *file) {
    if (file->buffer)
        return 0;
    if (!file->capacity)
        file->capacity = BUFSIZ;
    file->buffer = malloc(file->capacity);
    if (file->buffer)
        return 0;
    file->error = ENOMEM;
    return port_error(ENOMEM);
}

FILE *fopencookie(void *cookie, const char *mode, cookie_io_functions_t ops) {
    if (!mode || !*mode || (*mode != 'r' && *mode != 'w' && *mode != 'a')) {
        errno = EINVAL;
        return NULL;
    }
    FILE *f = calloc(1, sizeof(*f));
    if (!f) {
        errno = ENOMEM;
        return NULL;
    }
    f->cookie = cookie;
    f->ops = ops;
    f->fd = -1;
    f->pushback = EOF;
    f->next = streams;
    streams = f;
    return f;
}

FILE *open_memstream(char **memory, size_t *size) {
    FILE *f = calloc(1, sizeof(*f));
    if (!f || !(f->buffer = calloc(1, 1))) {
        free(f);
        errno = ENOMEM;
        return NULL;
    }
    f->memory = memory;
    f->size = size;
    f->capacity = 1;
    f->borrowed = f->writing = 1;
    f->fd = -1;
    f->pushback = EOF;
    f->next = streams;
    streams = f;
    return f;
}

FILE *fdopen(int fd, const char *mode) {
    if (!*mode || fcntl(fd, F_GETFD) < 0)
        return NULL;
    FILE *file = malloc(sizeof(*file));
    if (!file) {
        errno = ENOMEM;
        return NULL;
    }
    *file = (FILE){.fd = fd, .pushback = EOF, .next = streams};
    streams = file;
    return file;
}

FILE *tmpfile(void) {
    char path[] = "/tmp/file-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return NULL;
    FILE *stream = !unlink(path) ? fdopen(fd, "w+b") : NULL;
    if (!stream)
        close(fd);
    return stream;
}

static int open_stream(const char *path, const char *mode) {
    int flags = strchr(mode, '+') ? O_RDWR : *mode == 'r' ? O_RDONLY : O_WRONLY;
    if (*mode == 'w')
        flags |= O_CREAT | O_TRUNC;
    else if (*mode == 'a')
        flags |= O_CREAT | O_APPEND;
    else if (*mode != 'r') {
        return port_error(EINVAL);
    }
    if (strchr(mode, 'e'))
        flags |= O_CLOEXEC;
    if (strchr(mode, 'x'))
        flags |= O_EXCL;
    return open(path, flags, 0666);
}

FILE *fopen(const char *path, const char *mode) {
    int fd = open_stream(path, mode);
    if (fd < 0)
        return NULL;
    FILE *file = fdopen(fd, mode);
    if (!file)
        close(fd);
    return file;
}

FILE *freopen(const char *path, const char *mode, FILE *file) {
    if (!path || file->fd < 0) {
        errno = ENOTSUP;
        return NULL;
    }
    if (file->writing)
        (void)fflush(file);
    int original = file->fd;
    int fd = open_stream(path, mode);
    if (fd >= 0 && fd != original) {
        int kept = dup2(fd, original);
        (void)close(fd);
        fd = kept;
        if (fd >= 0 && strchr(mode, 'e'))
            (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    if (fd < 0)
        (void)close(original);
    (void)fpurge(file);
    clearerr(file);
    file->fd = fd;
    return fd >= 0 ? file : NULL;
}
int fclose(FILE *file) {
    int result = file->writing ? fflush(file) : 0;
    if (file->ops.close && file->ops.close(file->cookie))
        result = EOF;
    if (file->fd >= 0 && close(file->fd))
        result = EOF;
    if (!file->borrowed)
        free(file->buffer);
    FILE **link = &streams;
    while (*link && *link != file)
        link = &(*link)->next;
    if (*link) {
        *link = file->next;
        free(file);
    } else
        *file = (FILE){.fd = -1, .pushback = EOF};
    return result;
}

static bool refill(FILE *file) {
    if (file->eof || file->error || ensure_buffer(file))
        return false;
    ssize_t count =
        file->ops.read
            ? file->ops.read(file->cookie, (char *)file->buffer, file->capacity)
            : read(file->fd, file->buffer, file->capacity);
    if (count <= 0) {
        file->error = count < 0 ? errno : 0;
        file->eof = !count;
        return false;
    }
    file->length = (size_t)count;
    file->position = 0;
    return true;
}

int fgetc(FILE *file) {
    if (file->writing && fflush(file))
        return EOF;
    if (file->pushback != EOF) {
        int c = file->pushback;
        file->pushback = EOF;
        return c;
    }
    if (file->position == file->length && !refill(file))
        return EOF;
    return file->buffer[file->position++];
}

int getchar(void) { return fgetc(stdin); }

int ungetc(int c, FILE *file) {
    if (c == EOF || file->pushback != EOF)
        return EOF;
    file->eof = 0;
    return file->pushback = (unsigned char)c;
}

char *fgets(char *text, int size, FILE *file) {
    if (size < 1)
        return NULL;
    int i = 0;
    while (i + 1 < size) {
        int c = fgetc(file);
        if (c == EOF)
            break;
        text[i++] = (char)c;
        if (c == '\n')
            break;
    }
    text[i] = 0;
    return i || size == 1 ? text : NULL;
}

ssize_t getline(char **text, size_t *size, FILE *file) {
    if (!text || !size)
        return port_error(EINVAL);
    if (file->writing && fflush(file))
        return -1;
    size_t length = 0;
    for (;;) {
        const uint8_t *data;
        size_t count;
        uint8_t pushed = (uint8_t)file->pushback;
        bool have_pushback = file->pushback != EOF;
        if (have_pushback) {
            data = &pushed;
            count = 1;
        } else {
            if (file->position == file->length && !refill(file))
                return length ? (ssize_t)length : -1;
            data = file->buffer + file->position;
            count = file->length - file->position;
        }
        const uint8_t *newline = memchr(data, '\n', count);
        if (newline)
            count = (size_t)(newline - data) + 1;
        if (count > SSIZE_MAX - length)
            return port_error(EOVERFLOW);
        size_t needed = length + count + 1;
        if (!*text || needed > *size) {
            size_t capacity = *text && *size > 128 ? *size : 128;
            if (capacity <= SIZE_MAX / 2)
                capacity *= 2;
            if (capacity < needed)
                capacity = needed;
            char *next = realloc(*text, capacity);
            if (!next)
                return port_error(ENOMEM);
            *text = next;
            *size = capacity;
        }
        memcpy(*text + length, data, count);
        length += count;
        (*text)[length] = 0;
        if (have_pushback)
            file->pushback = EOF;
        else
            file->position += count;
        if (newline)
            return (ssize_t)length;
    }
}

size_t fread(void *buffer, size_t size, size_t count, FILE *file) {
    if (!size || count > SIZE_MAX / size)
        return 0;
    size_t i = 0;
    while (i < count * size) {
        int c = fgetc(file);
        if (c == EOF)
            break;
        ((uint8_t *)buffer)[i++] = (uint8_t)c;
    }
    return i / size;
}

size_t fwrite(const void *data, size_t size, size_t count, FILE *file) {
    if (!size || count > SIZE_MAX / size)
        return 0;
    if (file->memory) {
        size_t end;
        if (__builtin_add_overflow(file->position, count * size, &end) ||
            end == SIZE_MAX)
            goto nomem;
        if (end >= file->capacity) {
            size_t capacity = end > (SIZE_MAX - 1) / 2 ? end + 1 : end * 2 + 1;
            uint8_t *next = realloc(file->buffer, capacity);
            if (!next)
                goto nomem;
            file->buffer = next;
            file->capacity = capacity;
        }
        if (file->position > file->length)
            memset(file->buffer + file->length, 0,
                   file->position - file->length);
        memcpy(file->buffer + file->position, data, count * size);
        file->position = end;
        if (end >= file->length) {
            file->length = end;
            file->buffer[end] = 0;
        }
        return count;
    nomem:
        file->error = errno = ENOMEM;
        return 0;
    }
    if (!file->writing &&
        (file->position < file->length || file->pushback != EOF) &&
        fflush(file))
        return 0;
    if (!file->writing)
        file->position = file->length = 0;
    const uint8_t *bytes = data;
    if (file->mode == _IONBF)
        return send_bytes(file, bytes, size * count) / size;
    if (ensure_buffer(file))
        return 0;
    size_t done = 0;
    while (done < size * count) {
        size_t amount = size * count - done;
        if (amount > file->capacity - file->length)
            amount = file->capacity - file->length;
        memcpy(file->buffer + file->length, bytes + done, amount);
        bool newline =
            file->mode == _IOLBF && memchr(bytes + done, '\n', amount);
        file->writing = 1;
        file->length += amount;
        done += amount;
        if ((newline || file->length == file->capacity) && fflush(file))
            break;
    }
    return done / size;
}

int fputs(const char *s, FILE *f) {
    size_t n = strlen(s);
    return fwrite(s, 1, n, f) == n ? 0 : EOF;
}
int fputc(int c, FILE *f) {
    unsigned char byte = (unsigned char)c;
    return fwrite(&byte, 1, 1, f) == 1 ? byte : EOF;
}
int putchar(int c) { return fputc(c, stdout); }
int puts(const char *s) {
    return fputs(s, stdout) == EOF ? EOF : putchar('\n');
}

int vfprintf(FILE *file, const char *format, va_list ap) {
    char *line;
    int n = vasprintf(&line, format, ap);
    if (n < 0)
        return n;
    if (fwrite(line, 1, (size_t)n, file) != (size_t)n)
        n = -1;
    free(line);
    return n;
}
int vprintf(const char *format, va_list ap) {
    return vfprintf(stdout, format, ap);
}
int printf(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int n = vprintf(format, ap);
    va_end(ap);
    return n;
}
int fprintf(FILE *file, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int n = vfprintf(file, format, ap);
    va_end(ap);
    return n;
}
int vsprintf(char *text, const char *format, va_list ap) {
    return uvsnprintf(text, SIZE_MAX, format, ap);
}
int sprintf(char *text, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int n = vsprintf(text, format, ap);
    va_end(ap);
    return n;
}
void perror(const char *name) {
    fprintf(stderr, "%s%s%s\n", name ? name : "", name && *name ? ": " : "",
            strerror(errno));
}
int fseek(FILE *file, long offset, int whence) {
    return fseeko(file, offset, whence);
}

int fseeko(FILE *file, off_t offset, int whence) {
    if (file->memory) {
        if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
            return port_error(EINVAL);
        size_t base = whence == SEEK_END   ? file->length
                      : whence == SEEK_CUR ? file->position
                                           : 0;
        size_t position;
        if (__builtin_add_overflow(base, offset, &position))
            return port_error(EINVAL);
        file->position = position;
        return 0;
    }
    if (file->writing && fflush(file))
        return -1;
    if (whence == SEEK_CUR)
        offset -=
            (long)(file->length - file->position) + (file->pushback != EOF);
    if (seek_stream(file, offset, whence) < 0)
        return -1;
    file->length = file->position = 0;
    file->pushback = EOF;
    file->eof = 0;
    return 0;
}
off_t ftello(FILE *file) {
    if (file->memory)
        return file->position > INT64_MAX ? port_error(EOVERFLOW)
                                          : (off_t)file->position;
    off_t pos = seek_stream(file, 0, SEEK_CUR);
    if (pos < 0)
        return -1;
    if (file->writing)
        pos += (off_t)file->length;
    else
        pos -= (off_t)(file->length - file->position) + (file->pushback != EOF);
    return pos;
}

long ftell(FILE *file) {
    off_t pos = ftello(file);
    if (pos > LONG_MAX || pos < LONG_MIN)
        return port_error(EOVERFLOW);
    return (long)pos;
}
int fgetpos(FILE *file, fpos_t *position) {
    off_t offset = ftello(file);
    if (offset < 0)
        return -1;
    *position = offset;
    return 0;
}

int fsetpos(FILE *file, const fpos_t *position) {
    return fseeko(file, *position, SEEK_SET);
}

void rewind(FILE *file) {
    (void)fseek(file, 0, SEEK_SET);
    clearerr(file);
}
