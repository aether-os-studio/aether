#include "port.h"
#include <aether/info.h>
#include <limits.h>
#include <sys/random.h>
#include <sys/stat.h>

ssize_t getrandom(void *buffer, size_t length, unsigned flags) {
    if (flags & ~(GRND_RANDOM | GRND_NONBLOCK))
        return port_error(EINVAL);
    if (length > INTPTR_MAX)
        length = INTPTR_MAX;
    size_t done = 0;
    while (done < length) {
        size_t n = length - done;
        if (n > AETHER_INFO_RANDOM_MAX)
            n = AETHER_INFO_RANDOM_MAX;
        int64_t result = aether_get_kernel_info(AETHER_INFO_RANDOM, 0,
                                                (uint8_t *)buffer + done, n);
        if (result == AETHER_BUSY && !(flags & GRND_NONBLOCK) && !done) {
            (void)aether_yield();
            continue;
        }
        if (result <= 0)
            return done ? (ssize_t)done : port_status((int)result);
        done += (size_t)result;
    }
    return (ssize_t)done;
}

/* rand has its own repeatable sequence, separate from the entropy source. */
static unsigned sequence = 1;
void srand(unsigned seed) { sequence = seed; }
int rand(void) {
    sequence = sequence * 1103515245U + 12345U;
    return (int)((sequence >> 1) & RAND_MAX);
}

void arc4random_buf(void *buffer, size_t length) {
    unsigned char *bytes = buffer;
    while (length) {
        size_t chunk = length < sizeof(uint64_t) ? length : sizeof(uint64_t);
        uint64_t value;
        if (getrandom(&value, sizeof(value), 0) < 0)
            value = ((uint64_t)(unsigned)rand() << 32) ^ (unsigned)rand();
        memcpy(bytes, &value, chunk);
        bytes += chunk;
        length -= chunk;
    }
}

unsigned arc4random(void) {
    unsigned value;
    arc4random_buf(&value, sizeof(value));
    return value;
}

static int temporary(char *pattern, bool directory, int tail, int flags) {
    static const char alphabet[] =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    size_t length = strlen(pattern);
    if (tail < 0 || (size_t)tail > length || length - tail < 6 ||
        memcmp(pattern + length - tail - 6, "XXXXXX", 6))
        return port_error(EINVAL);
    char *suffix = pattern + length - tail - 6;
    for (;;) {
        uint64_t value;
        ssize_t n = getrandom(&value, sizeof(value), 0);
        if (n < 0)
            return -1;
        if (n != sizeof(value))
            return port_error(EIO);
        for (size_t i = 0; i < 6; ++i) {
            suffix[i] = alphabet[value % (sizeof(alphabet) - 1)];
            value /= sizeof(alphabet) - 1;
        }
        int result =
            directory ? mkdir(pattern, 0700)
                      : open(pattern, O_RDWR | O_CREAT | O_EXCL | flags, 0600);
        if (result >= 0 || errno != EEXIST)
            return result;
    }
}

int mkstemp(char *pattern) { return temporary(pattern, false, 0, 0); }
int mkstemps(char *pattern, int tail) {
    return temporary(pattern, false, tail, 0);
}
int mkostemp(char *pattern, int flags) {
    return temporary(pattern, false, 0, flags & ~O_ACCMODE);
}
char *mkdtemp(char *pattern) {
    return temporary(pattern, true, 0, 0) ? NULL : pattern;
}
