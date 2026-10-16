/* The machine stays answerable while a program is being loaded. */

#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The program whose loading the keyboard has to survive, and the argument that
 * says not to measure anything. */
static const char burden[] = "/tests/inputload.elf";
static const char burden_argument[] = "--burden";

/* The argument that says something else in the boot keeps the machine running
 * after this program's marker. */
static const char paired_argument[] = "--paired";

/* How many times the program is loaded. See the note at the top. */
#define ROUNDS 8

/* The keyboard, which is the device a compositor reads its keys from. */
static const char keyboard[] = "/dev/input/event0";

/* How long a read of the keyboard may take while a program is loading. */
#define ALLOWED_MICROSECONDS 20000

/* How long to wait for the keyboard node: the server publishes it, and may not
 * have found the device when a program started beside it runs. */
#define OPEN_ATTEMPTS 2000U
#define OPEN_PAUSE_NS 1000000L

static void say(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

static void say_number(const char *text, long value) {
    char line[176];
    int length = snprintf(line, sizeof(line), "%s%ld", text, value);
    if (length > 0)
        say(line);
}

/* How many nanoseconds have passed on the clock that does not move. */
static uint64_t now_ns(void) {
    struct timespec moment;
    if (clock_gettime(CLOCK_MONOTONIC, &moment) != 0)
        return 0;
    return (uint64_t)moment.tv_sec * 1000000000ULL + (uint64_t)moment.tv_nsec;
}

int main(int count, char **arguments) {
    /* Started by the run below as the program to be loaded: the whole of what
     * it has to do then is be a program, and return. */
    if (count > 1 && strcmp(arguments[1], burden_argument) == 0)
        return 0;
    /* Started beside other work rather than as the boot's whole reason for
     * being: that work is what keeps the machine up afterwards. */
    bool paired = count > 1 && strcmp(arguments[1], paired_argument) == 0;

    int descriptor = -1;
    for (unsigned int attempt = 0; attempt < OPEN_ATTEMPTS; ++attempt) {
        descriptor = open(keyboard, O_RDONLY | O_NONBLOCK);
        if (descriptor >= 0)
            break;
        struct timespec pause = {.tv_sec = 0, .tv_nsec = OPEN_PAUSE_NS};
        (void)nanosleep(&pause, NULL);
    }
    if (descriptor < 0) {
        say("inputload: the keyboard node cannot be opened");
        return 1;
    }
    /* The read that is timed has to be one the device would answer, and an
     * empty non-blocking read is that answer. */
    unsigned char events[64];
    if (read(descriptor, events, sizeof(events)) >= 0 || errno != EAGAIN) {
        say("inputload: an idle keyboard did not answer EAGAIN before the "
            "load began");
        return 1;
    }

    pid_t child = fork();
    if (child < 0) {
        say("inputload: the program that does the loading cannot be forked");
        return 1;
    }
    if (child == 0) {
        /* One load per round, each a separate program because a load that
         * succeeds replaces the process that asked for it: the one that was
         * loaded cannot ask for the next. */
        for (int round = 0; round < ROUNDS; ++round) {
            pid_t loader = fork();
            if (loader < 0)
                _exit(127);
            if (loader == 0) {
                char *const arguments[] = {(char *)(uintptr_t)burden,
                                           (char *)(uintptr_t)burden_argument,
                                           NULL};
                execv(burden, arguments);
                /* Reached only if the program could not be started at all,
                 * which is a different failure from the one being looked for
                 * and is reported as its own status rather than as a slow
                 * keyboard. */
                _exit(127);
            }
            int ignored = 0;
            while (waitpid(loader, &ignored, 0) < 0)
                ;
        }
        _exit(0);
    }

    /* While that runs, ask the keyboard for something as fast as the machine
     * will let this process ask. */
    uint64_t worst = 0;
    long answers = 0;
    int status = 0;
    bool finished = false;
    while (!finished) {
        uint64_t began = now_ns();
        ssize_t taken = read(descriptor, events, sizeof(events));
        uint64_t ended = now_ns();
        if (taken < 0 && errno == EAGAIN) {
            uint64_t took = ended - began;
            if (took > worst)
                worst = took;
            ++answers;
        }
        /* The child is checked between reads rather than waited on, because
         * waiting is the one thing this process must not do: what is being
         * measured is the reads it makes while the load is going on. */
        if (waitpid(child, &status, WNOHANG) == child)
            finished = true;
    }

    say_number("inputload: the worst a read of the keyboard took while a "
               "program was loading, microseconds ",
               (long)(worst / 1000));
    say_number("inputload: reads of the keyboard answered while it was "
               "loading ",
               answers);

    if (answers == 0) {
        say("inputload: the keyboard was never read while a program was "
            "loading");
        (void)close(descriptor);
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        /* The program was never loaded, so nothing was measured: the reads
         * above were answered by an idle machine, and a fast answer here would
         * be a check of nothing passing. */
        say("inputload: the program whose loading is measured was not "
            "started at all");
        (void)close(descriptor);
        return 1;
    }
    if (worst / 1000 > ALLOWED_MICROSECONDS) {
        say_number("inputload: a read of the keyboard was held for that many "
                   "microseconds, and no more than ",
                   ALLOWED_MICROSECONDS);
        (void)close(descriptor);
        return 1;
    }

    say("inputload: the keyboard stays readable while a program is being "
        "loaded");
    (void)close(descriptor);
    /* The check is over and the machine is not: the runner reads the marker and
     * then wants the machine still running. In a boot that runs this program
     * beside other work, that work is what keeps the machine up; where it is
     * the whole boot, this waits on a read that only a keypress would answer.
     */
    if (paired)
        return 0;
    int waiting = open(keyboard, O_RDONLY);
    if (waiting >= 0) {
        char one[64];
        (void)read(waiting, one, sizeof(one));
    }
    return 0;
}
