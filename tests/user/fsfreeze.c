/* A filesystem whose service goes away and comes back: a request that reaches
 * it while it is away waits rather than fails, and the machine runs on. */

#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The store's device, the place it is mounted, and the file whose creation is
 * what asks the store to leave. */
#define DEVICE "/dev/vda"
#define STORE "/store"
#define TRIGGER STORE "/trigger"

/* The store is away for six seconds, so a request that waited spent most of
 * them, and one that did not answers in well under one. */
#define WAITED_MICROSECONDS 3000000ULL
#define PROMPT_MICROSECONDS 1000000ULL

/* How long the program waits for something another program has to make. */
#define WAIT_ATTEMPTS 2000U
#define WAIT_NANOSECONDS 1000000L

static void say(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* A sentence with one number in it, for the failures whose cause is a value. */
static void say_number(const char *text, int value) {
    char line[96];
    size_t used = 0;
    while (text[used] != 0 && used < sizeof(line) - 12)
        line[used++] = text[used];
    bool negative = value < 0;
    unsigned int digits = (unsigned int)(negative ? -value : value);
    if (negative)
        line[used++] = '-';
    size_t start = used;
    do {
        line[used++] = (char)('0' + digits % 10U);
        digits /= 10U;
    } while (digits != 0);
    for (size_t head = start, tail = used - 1; head < tail; ++head, --tail) {
        char swap = line[head];
        line[head] = line[tail];
        line[tail] = swap;
    }
    (void)aether_log_print(AETHER_LOG_INFO, line, used);
}

static uint64_t now_microseconds(void) {
    struct timespec moment;
    if (clock_gettime(CLOCK_MONOTONIC, &moment) != 0)
        return 0;
    return (uint64_t)moment.tv_sec * 1000000ULL +
           (uint64_t)moment.tv_nsec / 1000ULL;
}

static void rest(void) {
    struct timespec pause = {.tv_sec = 0, .tv_nsec = WAIT_NANOSECONDS};
    (void)nanosleep(&pause, NULL);
}

/* The device node is published once the block client has found the driver,
 * which happens after this program was started. */
static bool device_is_there(void) {
    for (unsigned int attempt = 0; attempt < WAIT_ATTEMPTS; ++attempt) {
        struct stat status;
        if (stat(DEVICE, &status) == 0)
            return true;
        rest();
    }
    return false;
}

/* Mounting is a request the server makes of the service, so it may be told to
 * ask again rather than refused while the service is coming up. */
static bool mounted(void) {
    for (unsigned int attempt = 0; attempt < WAIT_ATTEMPTS; ++attempt) {
        if (mount(DEVICE, STORE, "ext2", 0, NULL) == 0)
            return true;
        if (errno != ENOENT && errno != EAGAIN && errno != EBUSY)
            return false;
        rest();
    }
    return false;
}

/* Ask the store for something it does not have: an answer is what says the
 * client is connected to a store rather than waiting for one. */
static bool answered(void) {
    struct stat status;
    if (stat(STORE "/nothing", &status) == 0) {
        say("fs-freeze: the store answered for what it has not got");
        return false;
    }
    if (errno == ENOENT)
        return true;
    say_number("fs-freeze: the store refused with errno ", errno);
    return false;
}

static bool independent_requests(void) {
    pid_t child = fork();
    if (child < 0)
        return false;
    if (child == 0) {
        struct stat status;
        uint64_t start = now_microseconds();
        int result = stat(STORE "/slow", &status);
        _exit(result == -1 && errno == ENOENT &&
                      now_microseconds() - start >= 900000
                  ? 0
                  : 1);
    }
    struct stat status;
    bool pending = false;
    for (unsigned int attempt = 0; attempt < WAIT_ATTEMPTS; ++attempt) {
        char path[64];
        snprintf(path, sizeof(path), STORE "/pending-%u", attempt);
        if (stat(path, &status) == 0) {
            pending = true;
            break;
        }
        rest();
    }
    uint64_t start = now_microseconds();
    int result = stat(STORE "/fast", &status);
    uint64_t elapsed = now_microseconds() - start;
    bool fast = result == -1 && errno == ENOENT && elapsed < 500000;
    say_number("fs-freeze: independent request microseconds ", (int)elapsed);
    int finished = 0;
    bool slow = waitpid(child, &finished, 0) == child && WIFEXITED(finished) &&
                WEXITSTATUS(finished) == 0;
    if (!pending || !fast || !slow) {
        say("fs-freeze: independent I/O blocked behind a slow request");
        return false;
    }
    say("fs-freeze: independent filesystem requests completed while a slow "
        "request waited");
    return true;
}

int main(void) {
    if (!device_is_there()) {
        say("fs-freeze: the store's device node never appeared");
        return 1;
    }
    if (!mounted()) {
        say("fs-freeze: the store could not be mounted");
        return 1;
    }
    if (!answered()) {
        say("fs-freeze: the store did not answer for what it has not got");
        return 1;
    }
    if (!independent_requests())
        return 1;
    /* What happens while the store is away has to happen in another program:
     * this one is the one that waits. */
    pid_t child = fork();
    if (child < 0) {
        say("fs-freeze: the program that watches the machine cannot be forked");
        return 1;
    }
    if (child == 0) {
        struct timespec pause = {.tv_sec = 1, .tv_nsec = 0};
        (void)nanosleep(&pause, NULL);
        const char alive[] =
            "fs-freeze: the machine answered while the filesystem was frozen";
        (void)aether_log_print(AETHER_LOG_INFO, alive, sizeof(alive) - 1);
        return 0;
    }
    /* Asking the store to make something is what puts it away: the answer to
     * this is the last one it gives, and what it says does not matter. */
    int trigger = open(TRIGGER, O_CREAT | O_WRONLY, 0644);
    if (trigger >= 0)
        (void)close(trigger);
    uint64_t began = now_microseconds();
    struct stat status;
    int result = stat(STORE "/waiting", &status);
    int failure = errno;
    uint64_t waited = now_microseconds() - began;
    int finished = 0;
    /* The other program ran to its end while this one waited, which is what
     * tells a request being held from a machine that stopped. */
    bool ran = waitpid(child, &finished, WNOHANG) == child;
    if (result == 0) {
        say("fs-freeze: the filesystem answered for what its store has not "
            "got");
        return 1;
    }
    if (failure != ENOENT) {
        say("fs-freeze: a request was refused rather than held while the "
            "filesystem was away");
        return 1;
    }
    if (waited < WAITED_MICROSECONDS) {
        say("fs-freeze: the request was not held for as long as the store was "
            "away");
        return 1;
    }
    if (!ran) {
        say("fs-freeze: the machine was not running while the request waited");
        return 1;
    }
    /* And a store that is back answers again, at once. */
    began = now_microseconds();
    (void)stat(STORE "/after", &status);
    uint64_t prompt = now_microseconds() - began;
    if (prompt > PROMPT_MICROSECONDS) {
        say("fs-freeze: the filesystem did not come back with its store");
        return 1;
    }
    say("posix: the filesystem froze while its service was away");
    return 0;
}
