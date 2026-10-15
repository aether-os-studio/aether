/* What the machine's memory is doing, read the way a program reads it. */

#include <aether/info.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Enough to be unmistakable in a number that moves by a few pages on its own,
 * and small enough to fit in the smallest machine a check is given. */
#define CHUNK_BYTES (32U * 1024U * 1024U)
/* What the free memory has to have fallen by for the fall to be the chunk
 * rather than something else. */
#define FALLEN_MINIMUM_KB (CHUNK_BYTES / 2U / 1024U)
/* How long the free memory is given to come back after the chunk is given up.
 */
#define RECOVER_TIMEOUT_MS 2000

static const char *const fields[] = {
    "MemTotal:", "MemFree:",   "MemAvailable:", "Buffers:",
    "Cached:",   "SwapTotal:", "SwapFree:"};
#define FIELD_COUNT (sizeof(fields) / sizeof(fields[0]))

static uint64_t values[FIELD_COUNT];
static bool present[FIELD_COUNT];

static void fail(const char *what) {
    printf("meminfo: %s\n", what);
    exit(1);
}

/* Read the whole file. */
static size_t read_meminfo(char *text, size_t capacity) {
    int file = open("/proc/meminfo", O_RDONLY);
    if (file < 0) {
        printf("meminfo: /proc/meminfo could not be opened: %s\n",
               strerror(errno));
        exit(1);
    }
    size_t used = 0;
    while (used < capacity) {
        ssize_t got = read(file, text + used, capacity - used);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            printf("meminfo: /proc/meminfo could not be read: %s\n",
                   strerror(errno));
            exit(1);
        }
        if (got == 0)
            break;
        used += (size_t)got;
    }
    (void)close(file);
    text[used < capacity ? used : capacity - 1] = 0;
    return used;
}

/* One line at a time, matching the names this file is required to carry. */
static void parse(const char *text) {
    const char *at = text;
    while (*at != 0) {
        const char *end = strchr(at, '\n');
        if (end == NULL)
            end = at + strlen(at);
        for (size_t index = 0; index < FIELD_COUNT; ++index) {
            size_t length = strlen(fields[index]);
            if ((size_t)(end - at) < length ||
                memcmp(at, fields[index], length) != 0)
                continue;
            const char *number = at + length;
            while (number < end && (*number == ' ' || *number == '\t'))
                ++number;
            uint64_t value = 0;
            bool digits = false;
            while (number < end && *number >= '0' && *number <= '9') {
                value = value * 10 + (uint64_t)(*number - '0');
                digits = true;
                ++number;
            }
            /* The unit is not assumed. */
            while (number < end && (*number == ' ' || *number == '\t'))
                ++number;
            if (!digits || (size_t)(end - number) != 2 ||
                memcmp(number, "kB", 2) != 0) {
                printf("meminfo: [%.*s] is not a number of kilobytes\n",
                       (int)(end - at), at);
                exit(1);
            }
            if (present[index]) {
                printf("meminfo: %s is in the file more than once\n",
                       fields[index]);
                exit(1);
            }
            values[index] = value;
            present[index] = true;
        }
        at = *end == 0 ? end : end + 1;
    }
}

static uint64_t field(size_t index) {
    if (!present[index])
        fail("a field this file has to carry is missing");
    return values[index];
}

static uint64_t free_kilobytes(void) {
    static char text[8192];
    (void)read_meminfo(text, sizeof(text));
    memset(present, 0, sizeof(present));
    parse(text);
    return field(1);
}

int main(void) {
    static char text[8192];
    size_t length = read_meminfo(text, sizeof(text));
    if (length == 0)
        fail("/proc/meminfo is empty");
    parse(text);

    for (size_t index = 0; index < FIELD_COUNT; ++index)
        if (!present[index]) {
            printf("meminfo: %s is not in the file\n", fields[index]);
            return 1;
        }

    uint64_t total = field(0), free_now = field(1), available = field(2);
    if (total == 0)
        fail("the machine reports no memory at all");
    if (free_now == 0)
        fail("the machine reports no free memory at all");
    if (free_now > total)
        fail("there is more free memory than there is memory");
    if (available != free_now)
        fail("MemAvailable and MemFree disagree, and nothing here can "
             "reclaim between them");
    if (field(5) != 0 || field(6) != 0)
        fail("swap is reported on a machine that has none");
    if (field(3) != 0 || field(4) != 0)
        fail("a buffer cache or page cache is reported, and none is counted");

    /* The total, against the kernel's own count of the machine. Both are the
     * same memory; only one of them came through this file. */
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        (int64_t)sizeof(info))
        fail("the kernel would not say how much memory it has");
    uint64_t expected = (uint64_t)info.total_pages * info.page_size / 1024;
    if (total != expected) {
        printf("meminfo: the file says %llu kB and the kernel counts %llu kB\n",
               (unsigned long long)total, (unsigned long long)expected);
        return 1;
    }

    /* The free memory, against what a program holds. */
    uint64_t before = free_kilobytes();
    unsigned char *chunk = mmap(NULL, CHUNK_BYTES, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (chunk == MAP_FAILED)
        fail("a program could not map the memory it was going to hold");
    /* Every page, because a page that is only mapped has not been committed:
     * this kernel gives a page to a program when the program first writes to
     * it, so a chunk that is mapped and untouched costs the machine nothing and
     * the number would rightly not move for it. */
    for (size_t at = 0; at < CHUNK_BYTES; at += 4096U)
        chunk[at] = 1;

    uint64_t held = free_kilobytes();
    if (held + FALLEN_MINIMUM_KB > before) {
        printf("meminfo: %llu kB was free, %llu kB is free while a program "
               "holds %u kB of it\n",
               (unsigned long long)before, (unsigned long long)held,
               (unsigned)CHUNK_BYTES / 1024U);
        return 1;
    }

    if (munmap(chunk, CHUNK_BYTES) != 0)
        fail("a program could not give back the memory it held");

    /* And back up, once the memory is no longer held. */
    uint64_t after = held;
    for (unsigned int waited = 0; waited < RECOVER_TIMEOUT_MS; waited += 20) {
        after = free_kilobytes();
        if (after + 4096U >= before)
            break;
        usleep(20000);
    }
    if (after + 4096U < before) {
        printf("meminfo: %llu kB was free, %llu kB while the memory was held, "
               "and %llu kB after it was given back\n",
               (unsigned long long)before, (unsigned long long)held,
               (unsigned long long)after);
        return 1;
    }

    /* Printed before the marker and not instead of it: the harness waits for
     * the line below, and this one is in the log for reading. */
    printf("meminfo: total %llu kB, free %llu kB on a %u kB page machine\n",
           (unsigned long long)total, (unsigned long long)after,
           (unsigned)info.page_size);
    /* No apostrophes in this line: it is the marker the harness waits for, and
     * the harness is handed it through a shell word. */
    printf("meminfo: memory is reported, it agrees with the count the kernel "
           "keeps, and it moves with what a program holds\n");
    return 0;
}
