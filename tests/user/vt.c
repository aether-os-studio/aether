/* The virtual terminal check. */

#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/kd.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/vt.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

/* The major the virtual terminals are published under, and the numbers the
 * nodes have to carry. */
#define VT_MAJOR 4u
#define VT_NODE(number) (VT_MAJOR << 8 | (number))

/* One past the last terminal. */
#define VT_NODES 9u
#define ACTIVE_VT_PATH "/sys/class/tty/tty0/active"

static void complain(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* The name a terminal is published under. */
static void node_path(unsigned int number, char path[16]) {
    size_t at = 0;
    const char prefix[] = "/dev/tty";
    for (size_t index = 0; index < sizeof(prefix) - 1; ++index)
        path[at++] = prefix[index];
    /* The number is written from its last digit back so that the smallest one
     * does not come out with leading zeroes; a terminal is named tty1 and not
     * tty01. */
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + number % 10);
        number /= 10;
    } while (number != 0);
    while (count != 0)
        path[at++] = digits[--count];
    path[at] = 0;
}

/* Every node exists, is a character device of the terminal major, and carries
 * its own number. */
static int nodes_are_published(void) {
    for (unsigned int number = 0; number < VT_NODES; ++number) {
        char path[16];
        node_path(number, path);
        struct stat status;
        if (stat(path, &status) != 0) {
            complain("vt: a virtual terminal node is not published");
            return 1;
        }
        if ((status.st_mode & S_IFMT) != S_IFCHR ||
            status.st_rdev != (dev_t)VT_NODE(number)) {
            complain("vt: a virtual terminal node is not a character device "
                     "with its own number");
            return 1;
        }
    }
    return 0;
}

/* The mode is asked of the terminal and not of the node, so what says the
 * server kept it is reading it back through the same descriptor. */
static int mode_comes_back(int descriptor) {
    int mode = -1;
    if (ioctl(descriptor, KDGETMODE, &mode) != 0) {
        complain("vt: a terminal will not say which mode it is in");
        return 1;
    }
    /* A machine that came up with the screen already owned is a machine whose
     * console was never drawing, and there is nothing here that takes a
     * terminal over before a program asks. */
    if (mode != KD_TEXT) {
        complain("vt: a terminal nothing has taken is not in text mode");
        return 1;
    }
    if (ioctl(descriptor, KDSETMODE, KD_GRAPHICS) != 0 ||
        ioctl(descriptor, KDGETMODE, &mode) != 0 || mode != KD_GRAPHICS) {
        complain("vt: a terminal will not go into graphics mode");
        return 1;
    }
    if (ioctl(descriptor, KDSETMODE, KD_TEXT) != 0 ||
        ioctl(descriptor, KDGETMODE, &mode) != 0 || mode != KD_TEXT) {
        complain("vt: a terminal will not go back into text mode");
        return 1;
    }
    return 0;
}

/* Which terminal is on the screen, by the number the state reports rather than
 * by anything this program remembers asking for. */
static int active_is(int descriptor, int active_file, unsigned int expected) {
    struct vt_stat state = {0};
    if (ioctl(descriptor, VT_GETSTATE, &state) != 0) {
        complain("vt: the state of the terminals cannot be read");
        return 1;
    }
    if (state.v_active != expected) {
        complain(
            "vt: the terminal on the screen is not the one just asked for");
        return 1;
    }
    char wanted[16], current[sizeof(wanted)];
    int length = snprintf(wanted, sizeof(wanted), "tty%u\n", expected);
    struct stat status;
    if (lseek(active_file, 0, SEEK_SET) != 0 ||
        fstat(active_file, &status) != 0 || status.st_size != length ||
        read(active_file, current, sizeof(current)) != length ||
        memcmp(wanted, current, (size_t)length) != 0 ||
        read(active_file, current, sizeof(current)) != 0) {
        complain("vt: sysfs did not report the active terminal");
        return 1;
    }
    return 0;
}

static int fail(const char *text) {
    complain(text);
    return 1;
}

static bool succeeded(pid_t child) {
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0;
}

static int check_vt_sessions(void) {
    pid_t owner = fork();
    if (owner < 0)
        return fail("vt: cannot start the first terminal session");
    if (owner != 0)
        return succeeded(owner) ? 0 : fail("vt: controlling sessions overlap");

    if (setsid() < 0)
        _exit(1);
    int first = open("/dev/tty1", O_RDWR | O_NOCTTY);
    if (first < 0 || ioctl(first, TIOCSCTTY, 0) != 0 ||
        tcgetsid(first) != getpid())
        _exit(1);
    int inactive = open("/dev/tty2", O_RDWR | O_NOCTTY);
    struct termios settings;
    if (inactive < 0 || tcgetattr(inactive, &settings) != 0 ||
        close(inactive) != 0)
        _exit(1);
    pid_t other = fork();
    if (other < 0)
        _exit(1);
    if (other == 0) {
        int console = open("/dev/console", O_WRONLY | O_NOCTTY);
        if (console < 0 || setsid() < 0 || setuid(1000) != 0 ||
            ioctl(first, TIOCSCTTY, 1) != -1 || errno != EPERM ||
            tcgetsid(first) != -1 || errno != ENOTTY)
            _exit(1);
        if (tcgetattr(first, &settings) == 0)
            _exit(1);
        int second = open("/dev/tty2", O_RDWR | O_NOCTTY);
        if (second < 0 || ioctl(second, TIOCSCTTY, 0) != 0 ||
            tcgetsid(second) != getpid())
            _exit(1);
        int alias = open("/dev/tty", O_RDWR);
        int available;
        const char message[] = "vt: separate console output available\n";
        _exit(alias >= 0 && tcgetsid(alias) == getpid() &&
                      ioctl(second, VT_OPENQRY, &available) == 0 &&
                      available > 2 &&
                      write(console, message, sizeof(message) - 1) ==
                          sizeof(message) - 1
                  ? 0
                  : 1);
    }
    _exit(succeeded(other) && tcgetsid(first) == getpid() ? 0 : 1);
}

static bool received_signal(int fd, unsigned int number) {
    struct pollfd poll_fd = {.fd = fd, .events = POLLIN};
    struct signalfd_siginfo info;
    return poll(&poll_fd, 1, 2000) == 1 &&
           read(fd, &info, sizeof(info)) == sizeof(info) &&
           info.ssi_signo == number;
}

static int check_vt_notification(int screen, int active_file,
                                 unsigned int next) {
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    int reader = open(ACTIVE_VT_PATH, O_RDONLY | O_CLOEXEC);
    struct epoll_event event = {0};
    struct pollfd pending = {.fd = reader, .events = POLLPRI};
    /* logind subscribes with an empty mask and receives EPOLLERR. Each open
     * file description keeps its own pending notification until read. */
    if (epoll < 0 || reader < 0 ||
        epoll_ctl(epoll, EPOLL_CTL_ADD, active_file, &event) != 0 ||
        epoll_wait(epoll, &event, 1, 0) != 0 || poll(&pending, 1, 0) != 0 ||
        ioctl(screen, VT_ACTIVATE, (int)next) != 0 ||
        ioctl(screen, VT_WAITACTIVE, (int)next) != 0 ||
        epoll_wait(epoll, &event, 1, 2000) != 1 || event.events != EPOLLERR ||
        active_is(screen, active_file, next) != 0 ||
        epoll_wait(epoll, &event, 1, 0) != 0 || poll(&pending, 1, 2000) != 1 ||
        pending.revents != (POLLPRI | POLLERR) ||
        active_is(screen, reader, next) != 0 || poll(&pending, 1, 0) != 0)
        return fail("vt: active terminal change notification failed");
    (void)close(reader);
    (void)close(epoll);
    return 0;
}

static int check_vt_control(int first, int active_file, int next,
                            unsigned int initial) {
    int keyboard;
    if (ioctl(first, KDSKBMODE, K_OFF) != 0 ||
        ioctl(first, KDGKBMODE, &keyboard) != 0 || keyboard != K_OFF)
        return fail("vt: keyboard mode did not round-trip");

    pid_t child = fork();
    int status;
    if (child < 0)
        return fail("vt: cannot start the unprivileged test process");
    if (child == 0) {
        if (setsid() < 0 || setuid(1000) != 0 ||
            ioctl(first, KDSETMODE, KD_GRAPHICS) != -1 || errno != EPERM ||
            ioctl(first, VT_ACTIVATE, next) != -1 || errno != EPERM)
            _exit(1);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return fail("vt: unprivileged VT request was not denied");

    int release_signal = SIGRTMIN, acquire_signal = SIGRTMIN + 1;
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, release_signal);
    sigaddset(&mask, acquire_signal);
    if (sigprocmask(SIG_BLOCK, &mask, &old) != 0)
        return fail("vt: cannot block VT signals");
    int signals = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signals < 0)
        return fail("vt: cannot monitor VT signals");

    struct vt_mode mode = {
        .mode = VT_PROCESS, .relsig = release_signal, .acqsig = acquire_signal};
    struct vt_mode actual;
    if (ioctl(first, VT_SETMODE, &mode) != 0 ||
        ioctl(first, VT_GETMODE, &actual) != 0 || actual.mode != VT_PROCESS ||
        actual.relsig != release_signal || actual.acqsig != acquire_signal)
        return fail("vt: process mode did not round-trip");
    if (ioctl(first, VT_ACTIVATE, next) != 0 ||
        !received_signal(signals, release_signal) ||
        active_is(first, active_file, initial) != 0)
        return fail("vt: release did not wait for the controller");
    if (ioctl(first, VT_RELDISP, 1) != 0 ||
        active_is(first, active_file, (unsigned int)next) != 0)
        return fail("vt: approved release did not switch VTs");
    if (ioctl(first, VT_ACTIVATE, (int)initial) != 0 ||
        !received_signal(signals, acquire_signal) ||
        ioctl(first, VT_RELDISP, VT_ACKACQ) != 0)
        return fail("vt: controller could not acknowledge acquisition");

    mode = (struct vt_mode){.mode = VT_AUTO};
    if (ioctl(first, VT_SETMODE, &mode) != 0 ||
        ioctl(first, KDSKBMODE, K_UNICODE) != 0 || close(signals) != 0 ||
        sigprocmask(SIG_SETMASK, &old, NULL) != 0)
        return fail("vt: cannot restore VT control");
    return 0;
}

int main(void) {
    if (nodes_are_published() != 0 || check_vt_sessions() != 0)
        return 1;

    /* /dev/tty0 names whichever terminal is current, which at this point is
     * the one the machine came up on. It is the node a compositor opens. */
    int screen = open("/dev/tty0", O_RDWR);
    if (screen < 0) {
        complain("vt: /dev/tty0 cannot be opened");
        return 1;
    }
    struct vt_stat initial = {0};
    if (ioctl(screen, VT_GETSTATE, &initial) != 0) {
        complain("vt: the state of the terminals cannot be read");
        return 1;
    }
    /* The terminal a program gets is one of the eight, never the zero that
     * names "whichever is current" -- a number that came back as zero is a
     * server that handed the question back instead of answering it. */
    if (initial.v_active < 1 || initial.v_active >= VT_NODES) {
        complain("vt: the terminal on the screen is not one of the terminals");
        return 1;
    }
    int active_file = open(ACTIVE_VT_PATH, O_RDONLY | O_CLOEXEC);
    if (active_file < 0 ||
        active_is(screen, active_file, initial.v_active) != 0)
        return fail("vt: cannot read the initial terminal from sysfs");

    if (mode_comes_back(screen) != 0)
        return 1;

    /* A terminal nothing has taken, which is what a program that wants a screen
     * of its own asks for. */
    int free_terminal = -1;
    if (ioctl(screen, VT_OPENQRY, &free_terminal) != 0) {
        complain("vt: no terminal can be asked for");
        return 1;
    }
    if (free_terminal < 1 || free_terminal >= (int)VT_NODES) {
        complain("vt: the free terminal offered is not one of the terminals");
        return 1;
    }

    /* Its own node, so that what is taken over is that terminal and not
     * whichever one the descriptor on /dev/tty0 happens to name. */
    char path[16];
    node_path((unsigned int)free_terminal, path);
    int claimed = open(path, O_RDWR);
    if (claimed < 0) {
        complain("vt: a terminal offered as free cannot be opened");
        return 1;
    }

    /* Taking it over, and reading back that it happened. */
    int mode = -1;
    if (ioctl(claimed, KDGETMODE, &mode) != 0 || mode != KD_TEXT) {
        complain("vt: a terminal nothing has taken is not in text mode");
        return 1;
    }
    if (ioctl(claimed, KDSETMODE, KD_GRAPHICS) != 0) {
        complain("vt: a terminal will not go into graphics mode");
        return 1;
    }
    mode = -1;
    if (ioctl(claimed, KDGETMODE, &mode) != 0 || mode != KD_GRAPHICS) {
        complain("vt: a terminal that was taken over does not say so");
        return 1;
    }

    /* And it is no longer offered as free. */
    int other_free = -1;
    if (ioctl(screen, VT_OPENQRY, &other_free) != 0) {
        complain("vt: no terminal can be asked for");
        return 1;
    }
    if (other_free < 1 || other_free >= (int)VT_NODES) {
        complain("vt: the free terminal offered is not one of the terminals");
        return 1;
    }
    if (other_free == free_terminal) {
        complain("vt: a terminal that was taken over is still offered as free");
        return 1;
    }

    /* Switching to that other one, and reading back that the switch happened.
     */
    if (check_vt_notification(screen, active_file, (unsigned int)other_free) !=
        0)
        return 1;

    /* Two terminals, two modes, read through two descriptors at once. */
    mode = -1;
    if (ioctl(screen, KDGETMODE, &mode) != 0 || mode != KD_TEXT) {
        complain("vt: the terminal on the screen is not in text mode, though "
                 "nothing has taken it");
        return 1;
    }
    mode = -1;
    if (ioctl(claimed, KDGETMODE, &mode) != 0 || mode != KD_GRAPHICS) {
        complain("vt: a terminal that was taken over does not say so while "
                 "another terminal is on the screen");
        return 1;
    }

    /* Giving it back. */
    if (ioctl(claimed, KDSETMODE, KD_TEXT) != 0) {
        complain("vt: a terminal will not go back into text mode");
        return 1;
    }
    int released = -1;
    if (ioctl(screen, VT_OPENQRY, &released) != 0) {
        complain("vt: no terminal can be asked for");
        return 1;
    }
    if (released != free_terminal) {
        complain("vt: a terminal that was given back is not offered as free");
        return 1;
    }

    /* And back to the terminal the machine came up on, so that a program which
     * leaves the machine on a terminal it made does not leave the next one
     * looking at nothing. */
    if (ioctl(screen, VT_ACTIVATE, (int)initial.v_active) != 0 ||
        ioctl(screen, VT_WAITACTIVE, (int)initial.v_active) != 0) {
        complain("vt: the terminal on the screen cannot be switched back to");
        return 1;
    }
    if (active_is(screen, active_file, initial.v_active) != 0)
        return 1;

    node_path(initial.v_active, path);
    int initial_tty = open(path, O_RDWR | O_NOCTTY);
    if (initial_tty < 0 || check_vt_control(initial_tty, active_file,
                                            other_free, initial.v_active) != 0)
        return 1;
    (void)close(initial_tty);

    (void)close(claimed);
    (void)close(screen);
    (void)close(active_file);
    const char success[] =
        "vt: the virtual terminals are published, switch and are taken over";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return 0;
}
