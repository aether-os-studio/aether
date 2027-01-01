/* BusyBox libbb helpers for the selected applets. Files, streams and
 * directories all use the shared source-port SDK. */
#include "libbb.h"

int xfunc_error_retval = EXIT_FAILURE;

static void message(int error, const char *format, va_list args) {
    fprintf(stderr, "%s: ", applet_name);
    vfprintf(stderr, format, args);
    if (error)
        fprintf(stderr, ": %s", strerror(error));
    fputc('\n', stderr);
}

void bb_error_msg(const char *format, ...) {
    va_list args;
    va_start(args, format);
    message(0, format, args);
    va_end(args);
}

void bb_perror_msg(const char *format, ...) {
    va_list args;
    va_start(args, format);
    message(errno, format, args);
    va_end(args);
}

_Noreturn void bb_error_msg_and_die(const char *format, ...) {
    va_list args;
    va_start(args, format);
    message(0, format, args);
    va_end(args);
    xfunc_die();
}

_Noreturn void bb_show_usage(void) {
    bb_error_msg_and_die("invalid options or arguments");
}

_Noreturn void bb_perror_nomsg_and_die(void) {
    bb_error_msg_and_die("%s", strerror(errno));
}

void die_if_ferror_stdout(void) {
    if (ferror(stdout))
        bb_perror_nomsg_and_die();
}

void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p)
        bb_error_msg_and_die("out of memory");
    return p;
}

void *xzalloc(size_t size) { return memset(xmalloc(size), 0, size); }

char *xasprintf(const char *format, ...) {
    char *s;
    va_list args;
    va_start(args, format);
    int size = vasprintf(&s, format, args);
    va_end(args);
    if (size < 0)
        bb_perror_nomsg_and_die();
    return s;
}

unsigned string_array_len(char **array) {
    unsigned n = 0;
    while (array[n])
        ++n;
    return n;
}

static unsigned long number(const char *s, unsigned long limit, bool suffix) {
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    unsigned factor = 1;
    if (suffix && *end && !end[1]) {
        switch (*end) {
        case 'b':
            factor = 512;
            ++end;
            break;
        case 'k':
            factor = 1024;
            ++end;
            break;
        case 'm':
            factor = 1024 * 1024;
            ++end;
            break;
        }
    }
    if (errno || !isdigit(*s) || *end || n > limit / factor)
        bb_error_msg_and_die("invalid number '%s'", s);
    return n * factor;
}

unsigned xatoi_positive(const char *s) { return number(s, INT_MAX, false); }
unsigned xatou(const char *s) { return number(s, UINT_MAX, false); }

unsigned long xatoul_sfx(const char *s, void *suffixes UNUSED_PARAM) {
    return number(s, ULONG_MAX, true);
}

int open_or_warn_stdin(const char *path) {
    if (LONE_CHAR(path, '-'))
        return STDIN_FILENO;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        bb_perror_msg("%s", path);
    return fd;
}

FILE *fopen_or_warn_stdin(const char *path) {
    if (LONE_CHAR(path, '-'))
        return stdin;
    FILE *file = fopen(path, "r");
    if (!file)
        bb_perror_msg("%s", path);
    return file;
}

int fclose_if_not_stdin(FILE *file) { return file == stdin ? 0 : fclose(file); }

ssize_t safe_read(int fd, void *buffer, size_t size) {
    ssize_t n;
    do {
        n = read(fd, buffer, size);
    } while (n < 0 && errno == EINTR);
    return n;
}

DIR *warn_opendir(const char *path) {
    DIR *dir = opendir(path);
    if (!dir)
        bb_perror_msg("%s", path);
    return dir;
}

char *xmalloc_readlink_or_warn(const char *path) {
    for (size_t n = 128; n <= SSIZE_MAX; n *= 2) {
        char *value = xmalloc(n + 1);
        ssize_t used = readlink(path, value, n);
        if (used >= 0 && (size_t)used < n) {
            value[used] = 0;
            return value;
        }
        free(value);
        if (used < 0) {
            bb_perror_msg("%s", path);
            return NULL;
        }
    }
    bb_error_msg_and_die("link target too long");
}

const struct suffix_mult cwbkMG_suffixes[] = {
    {"c", 1},           {"w", 2},
    {"b", 512},         {"kB", 1000},
    {"k", 1024},        {"K", 1024},
    {"MB", 1000000},    {"M", 1024 * 1024},
    {"GB", 1000000000}, {"G", 1024 * 1024 * 1024},
    {NULL, 0}};

unsigned long long xatoull_sfx(const char *text,
                               const struct suffix_mult *suffix) {
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    unsigned factor = 1;
    if (*end) {
        while (suffix->suffix && strcmp(suffix->suffix, end))
            ++suffix;
        if (!suffix->suffix)
            bb_error_msg_and_die("invalid number '%s'", text);
        factor = suffix->multiplier;
    }
    if (errno || *text < '0' || *text > '9' || value > INT64_MAX / factor)
        bb_error_msg_and_die("invalid number '%s'", text);
    return value * factor;
}

unsigned long xatoul_range_sfx(const char *text, unsigned long minimum,
                               unsigned long maximum,
                               const struct suffix_mult *suffix) {
    unsigned long long value = xatoull_sfx(text, suffix);
    if (value < minimum || value > maximum)
        bb_error_msg_and_die("number out of range '%s'", text);
    return (unsigned long)value;
}

int xopen(const char *path, int flags) {
    int fd = open(path, flags, 0666);
    if (fd < 0)
        bb_simple_perror_msg_and_die(path);
    return fd;
}

void xmove_fd(int from, int to) {
    if (from != to && (dup2(from, to) < 0 || close(from)))
        bb_simple_perror_msg_and_die("redirect descriptor");
}

off_t xlseek(int fd, off_t offset, int whence) {
    off_t result = lseek(fd, offset, whence);
    if (result < 0)
        bb_simple_perror_msg_and_die("seek");
    return result;
}

ssize_t full_read(int fd, void *buffer, size_t length) {
    size_t used = 0;
    while (used < length) {
        ssize_t bytes = safe_read(fd, (uint8_t *)buffer + used, length - used);
        if (bytes < 0)
            return used ? (ssize_t)used : -1;
        if (!bytes)
            break;
        used += (size_t)bytes;
    }
    return (ssize_t)used;
}

FILE *xfopen_stdin(const char *path) {
    FILE *file = fopen_or_warn_stdin(path);
    if (!file)
        xfunc_die();
    return file;
}

char *xmalloc_fgetline(FILE *file) {
    char *line = NULL;
    size_t capacity = 0;
    ssize_t count = getline(&line, &capacity, file);
    if (count < 0) {
        free(line);
        if (!feof(file) && !ferror(file))
            bb_simple_perror_msg_and_die("read line");
        return NULL;
    }
    if (count && line[count - 1] == '\n')
        line[count - 1] = 0;
    return line;
}

char *strcasestr(const char *text, const char *needle) {
    size_t length = strlen(needle);
    do {
        if (strncasecmp(text, needle, length) == 0)
            return (char *)text;
    } while (*text++);
    return NULL;
}
