/* The pseudoterminal check. */

#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

/* The majors the pairs are published under, spelled out rather than computed:
 * the port's <sys/sysmacros.h> encodes a dev_t the way glibc does, so a node is
 * `major << 8 | minor`, and what is being checked is that the number arrives
 * rather than that this program can encode one. */
#define PTY_MASTER_MAJOR 137u
#define PTY_SLAVE_MAJOR 136u

static void complain(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* A line in the log before a wait that has no bound of its own. */
static void waiting(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* The same, with the number `errno` holds. */
static void complain_errno(const char *text, int value) {
    char buffer[160];
    size_t used = strlen(text);
    memcpy(buffer, text, used);
    buffer[used++] = ' ';
    unsigned int magnitude =
        value < 0 ? (unsigned int)(-value) : (unsigned int)value;
    char digits[12];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude != 0);
    if (value < 0)
        buffer[used++] = '-';
    while (count != 0)
        buffer[used++] = digits[--count];
    (void)aether_log_print(AETHER_LOG_INFO, buffer, used);
}

/* The number in a `/dev/pts/N` name, or `-1` if the name is not one. */
static long name_number(const char *name) {
    const char prefix[] = "/dev/pts/";
    for (size_t index = 0; index < sizeof(prefix) - 1; ++index)
        if (name[index] != prefix[index])
            return -1;
    long value = 0;
    size_t digits = 0;
    for (const char *cursor = name + sizeof(prefix) - 1; *cursor != '\0';
         ++cursor) {
        if (*cursor < '0' || *cursor > '9')
            return -1;
        value = value * 10 + (*cursor - '0');
        ++digits;
    }
    return digits == 0 ? -1 : value;
}

/* Whether `descriptor` is a character device of `major`, with `minor` on it
 * when `minor` is not -1. */
static int is_device(int descriptor, unsigned int major, long minor,
                     const char *what) {
    struct stat status;
    if (fstat(descriptor, &status) != 0) {
        complain(what);
        return 0;
    }
    if ((status.st_mode & S_IFMT) != S_IFCHR ||
        (unsigned int)(status.st_rdev >> 8) != major ||
        (minor >= 0 && (long)(status.st_rdev & 0xffu) != minor)) {
        complain(what);
        return 0;
    }
    return 1;
}

/* The second pair, and the lock that keeps its slave out of reach. */
static int the_lock_keeps_the_slave_shut(const char *first) {
    int other = posix_openpt(O_RDWR | O_NOCTTY);
    if (other < 0) {
        complain("pty: a second pair cannot be made");
        return 0;
    }
    char slave_name[64];
    if (ptsname_r(other, slave_name, sizeof slave_name) != 0) {
        complain("pty: a pair will not say what its slave is called");
        return 0;
    }
    long number = name_number(slave_name);
    if (number < 0) {
        complain("pty: the slave of a pair is not named after it");
        return 0;
    }
    if (strcmp(slave_name, first) == 0) {
        complain("pty: two pairs are named by the same node");
        return 0;
    }
    /* Before the unlock, so this open has to fail. */
    int refused = open(slave_name, O_RDWR | O_NOCTTY);
    if (refused >= 0) {
        (void)close(refused);
        complain("pty: a pair that has not been unlocked can be opened");
        return 0;
    }
    complain_errno("pty: the locked slave was refused with errno", errno);
    if (unlockpt(other) != 0) {
        complain_errno("pty: a pair will not be unlocked, errno", errno);
        return 0;
    }
    int slave = open(slave_name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        complain_errno("pty: a pair that was unlocked cannot be opened, errno",
                       errno);
        return 0;
    }
    if (!is_device(slave, PTY_SLAVE_MAJOR, number,
                   "pty: the slave of a pair is not the device it is named "
                   "after"))
        return 0;
    (void)close(slave);
    (void)close(other);
    return 1;
}

/* The window, set at the emulator's end and read at the program's. */
static int the_window_crosses(int master, int slave) {
    struct winsize wanted = {.ws_row = 37, .ws_col = 111};
    if (ioctl(master, TIOCSWINSZ, &wanted) != 0) {
        complain("pty: a window size cannot be set on a terminal");
        return 0;
    }
    struct winsize measured = {0, 0, 0, 0};
    if (ioctl(slave, TIOCGWINSZ, &measured) != 0) {
        complain("pty: a terminal will not say how big its window is");
        return 0;
    }
    if (measured.ws_row != wanted.ws_row || measured.ws_col != wanted.ws_col) {
        complain("pty: the window size one end sets is not the size the other "
                 "end reads");
        return 0;
    }
    return 1;
}

/* A line typed at the emulator, and both ends of what it produced. */
static int the_line_is_edited(int master, int slave) {
    const char typed[] = "abc\x7f"
                         "d\n";
    const char drawn[] = "abc\b \bd\r\n";
    const char line[] = "abd\n";
    const char printed[] = "hi\r\n";
    char buffer[64];

    if (write(master, typed, sizeof(typed) - 1) !=
        (ssize_t)(sizeof(typed) - 1)) {
        complain("pty: a line cannot be typed at a terminal");
        return 0;
    }
    ssize_t got = read(master, buffer, sizeof buffer);
    if (got != (ssize_t)(sizeof(drawn) - 1) ||
        memcmp(buffer, drawn, sizeof(drawn) - 1) != 0) {
        complain("pty: what was typed is not echoed back the way a terminal "
                 "draws it");
        return 0;
    }
    got = read(slave, buffer, sizeof buffer);
    if (got != (ssize_t)(sizeof(line) - 1) ||
        memcmp(buffer, line, sizeof(line) - 1) != 0) {
        complain("pty: the erase character did not take the letter out of the "
                 "line the program reads");
        return 0;
    }
    /* And the other direction, which is the output discipline: a program prints
     * a newline and the emulator is handed the carriage return that puts the
     * cursor back at the left margin. */
    if (write(slave, "hi\n", 3) != 3) {
        complain("pty: a program cannot write to its terminal");
        return 0;
    }
    got = read(master, buffer, sizeof buffer);
    if (got != (ssize_t)(sizeof(printed) - 1) ||
        memcmp(buffer, printed, sizeof(printed) - 1) != 0) {
        complain("pty: a newline written by the program is not turned into the "
                 "line ending a terminal draws");
        return 0;
    }
    return 1;
}

/* Where the program on the slave end tells the check what it has been sent. */
static int report = -1;

static void arrived(int number) {
    char letter = '?';
    if (number == SIGINT)
        letter = 'I';
    else if (number == SIGWINCH)
        letter = 'W';
    else if (number == SIGHUP)
        letter = 'H';
    if (report >= 0)
        (void)write(report, &letter, 1);
}

/* Wait for one letter from the child, saying first what was being waited for
 * so that a wait which never ends is legible in the log. */
static int awaited(int channel, char expected, const char *what) {
    char letter = 0;
    waiting(what);
    if (read(channel, &letter, 1) != 1 || letter != expected) {
        complain("pty: a signal was not delivered to the program on the "
                 "terminal");
        return 0;
    }
    return 1;
}

/* The three signals, which is the whole of what makes a pty a terminal rather
 * than a pair of pipes. */
static int the_signals_arrive(void) {
    int channel[2];
    if (pipe(channel) != 0) {
        complain("pty: the check cannot make itself a pipe");
        return 0;
    }
    int master = -1;
    pid_t child = forkpty(&master, NULL, NULL, NULL);
    if (child < 0) {
        complain_errno("pty: a terminal cannot be given to a program, errno",
                       errno);
        return 0;
    }
    if (child == 0) {
        /* The child never returns: it is the program on the terminal, and what
         * it does is wait for the signals. */
        (void)close(channel[0]);
        report = channel[1];
        if (signal(SIGINT, arrived) == SIG_ERR ||
            signal(SIGWINCH, arrived) == SIG_ERR ||
            signal(SIGHUP, arrived) == SIG_ERR) {
            /* Said instead of the readiness byte, so the parent's first wait is
             * answered by the failure rather than by a silence it cannot tell
             * from a hang. */
            (void)write(report, "E", 1);
            _exit(1);
        }
        /* Readiness, and not decoration: every signal below is raised on the
         * foreground process group of the pair, which is this process only once
         * `login_tty` has made it the session's. */
        (void)write(report, "R", 1);
        for (;;) {
            char byte = 0;
            ssize_t got = read(STDIN_FILENO, &byte, 1);
            /* A read a signal ended is the signal's own doing and not an
             * outcome to report: the letter the handler wrote has already said
             * what happened, and a second mark for the same signal would put
             * this end and the check at the other out of step. */
            if (got < 0 && errno == EINTR)
                continue;
            (void)write(report, got == 0 ? "0" : "+", 1);
            if (got == 0)
                break;
        }
        _exit(0);
    }
    (void)close(channel[1]);
    if (!awaited(
            channel[0], 'R',
            "pty: waiting for the program on the slave to take the terminal"))
        return 0;

    pid_t group = 0, session = 0;
    if (tcgetpgrp(master) != child || tcgetsid(master) != child ||
        ioctl(master, TIOCGPGRP, &group) != 0 || group != child ||
        ioctl(master, TIOCGSID, &session) != 0 || session != child ||
        tcsetpgrp(master, child) != -1 || errno != ENOTTY) {
        complain("pty: foreground group or session on the emulator's master");
        return 0;
    }
    /* `^C`, which must not reach the program as a byte. */
    if (write(master, "\x03", 1) != 1) {
        complain("pty: an interrupt cannot be typed at a terminal");
        return 0;
    }
    if (!awaited(channel[0], 'I',
                 "pty: typed ^C at the master, waiting for the program to be "
                 "interrupted"))
        return 0;

    /* A resize, from the emulator's end, which is the only end that knows. */
    struct winsize bigger = {.ws_row = 50, .ws_col = 132};
    if (ioctl(master, TIOCSWINSZ, &bigger) != 0) {
        complain("pty: a window size cannot be set on a terminal");
        return 0;
    }
    if (!awaited(channel[0], 'W',
                 "pty: resized the window, waiting for the program to be told"))
        return 0;

    /* And the emulator going away, which is a window being closed. */
    (void)close(master);
    if (!awaited(
            channel[0], 'H',
            "pty: closed the master, waiting for the program to be hung up"))
        return 0;

    /* The child is left to end on its own, which it does at the read that just
     * returned. */
    return 1;
}

int main(void) {
    int master = -1;
    int slave = -1;
    char name[64];
    /* The four calls `openpty` is, in order and by hand, so that a run that
     * stops here says which of them it was rather than only that the pair could
     * not be made. */
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) {
        complain_errno("pty: the multiplexer cannot be opened, errno", errno);
        return 1;
    }
    if (grantpt(master) != 0) {
        complain_errno("pty: the pair cannot be granted, errno", errno);
        return 1;
    }
    if (unlockpt(master) != 0) {
        complain_errno("pty: the pair cannot be unlocked, errno", errno);
        return 1;
    }
    if (ptsname_r(master, name, sizeof name) != 0) {
        complain_errno(
            "pty: the pair will not say what its slave is called, errno",
            errno);
        return 1;
    }
    (void)aether_log_print(AETHER_LOG_INFO, name, strlen(name));
    /* Whether the name resolves at all, asked before it is opened: the two
     * failures are different faults and only one of them is about opening. */
    struct stat probe;
    if (stat(name, &probe) != 0)
        complain_errno("pty: the slave is not a node at all, errno", errno);
    else
        complain_errno("pty: the slave is a node of mode", (int)probe.st_mode);
    slave = open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        complain_errno("pty: the slave cannot be opened, errno", errno);
        return 1;
    }

    /* The name, and the node it names. */
    long number = name_number(name);
    if (number < 0) {
        complain("pty: the slave of a pair is not named after it");
        return 1;
    }
    struct stat status;
    if (stat(name, &status) != 0) {
        complain("pty: the slave of a pair is not published as a node");
        return 1;
    }
    if ((status.st_mode & S_IFMT) != S_IFCHR ||
        status.st_rdev !=
            (dev_t)((PTY_SLAVE_MAJOR << 8) | (unsigned int)number)) {
        complain("pty: the node a slave is named by does not carry its own "
                 "number");
        return 1;
    }
    if (!is_device(master, PTY_MASTER_MAJOR, -1,
                   "pty: the master of a pair is not the multiplexer's device"))
        return 1;

    if (!the_lock_keeps_the_slave_shut(name))
        return 1;
    if (!the_window_crosses(master, slave))
        return 1;
    if (!the_line_is_edited(master, slave))
        return 1;

    (void)close(master);
    (void)close(slave);

    if (!the_signals_arrive())
        return 1;

    const char success[] = "pty: a terminal pair is named, locked, sized, "
                           "edited, echoed and hung up";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return 0;
}
