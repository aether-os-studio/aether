/* The virtual terminal check. */

#include <aether/syscall.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/kd.h>
#include <sys/stat.h>
#include <sys/vt.h>
#include <unistd.h>

/* The major the virtual terminals are published under, and the numbers the
 * nodes have to carry. */
#define VT_MAJOR 4u
#define VT_NODE(number) (VT_MAJOR << 8 | (number))

/* One past the last terminal. */
#define VT_NODES 9u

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
static int active_is(int descriptor, unsigned int expected) {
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
    return 0;
}

int main(void) {
    if (nodes_are_published() != 0)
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
    if (ioctl(screen, VT_ACTIVATE, other_free) != 0 ||
        ioctl(screen, VT_WAITACTIVE, other_free) != 0) {
        complain("vt: a terminal cannot be switched to");
        return 1;
    }
    if (active_is(screen, (unsigned int)other_free) != 0)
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
    if (active_is(screen, initial.v_active) != 0)
        return 1;

    (void)close(claimed);
    (void)close(screen);
    const char success[] =
        "vt: the virtual terminals are published, switch and are taken over";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return 0;
}
