/* The event device check: `/dev/input/eventN` as a program finds it. */

#include <aether/syscall.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdbool.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The major the event devices are published under, and the number the first one
 * has. */
#define INPUT_MAJOR 13u
#define INPUT_EVENT_FIRST 64u
#define INPUT_NODE(number) (INPUT_MAJOR << 8 | (INPUT_EVENT_FIRST + (number)))

/* The two devices are the keyboard and the mouse, in the order the driver
 * found them. The keyboard is the one this check presses. */
#define INPUT_DEVICES 2u
#define KEYBOARD 0u

/* What a key going down looks like. */
#define KEY_PRESSED 1

/* One event is evdev's struct, and a read is answered in whole ones. */
#define EVENT_BYTES 24u
#define EVENT_LIMIT 64u

static void complain(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

/* The same, with the number that came with it. */
static void complain_number(const char *text, long number) {
    char line[160];
    size_t at = 0;
    while (text[at] != 0 && at + 24 < sizeof(line)) {
        line[at] = text[at];
        ++at;
    }
    if (number < 0) {
        line[at++] = '-';
        number = -number;
    }
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(number % 10));
        number /= 10;
    } while (number != 0);
    while (count != 0)
        line[at++] = digits[--count];
    line[at] = 0;
    (void)aether_log_print(AETHER_LOG_INFO, line, at);
}

/* The name a device is published under, built from the prefix and the number.
 */
static void node_named(const char *prefix, unsigned int number, char *out,
                       size_t room) {
    /* Built in a buffer that is large for either spelling and copied down, so
     * that the bound the caller gave is applied once, at the end, rather than
     * being a second condition inside each loop -- which is where a prefix that
     * is longer than the room silently loses its last letters. */
    char text[32];
    size_t at = 0;
    for (size_t index = 0; prefix[index] != 0; ++index)
        text[at++] = prefix[index];
    /* The number is written from its last digit back so that the first device
     * is `event0` and not `event00`. */
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(number % 10u));
        number /= 10u;
    } while (number != 0);
    while (count != 0)
        text[at++] = digits[--count];
    text[at] = 0;
    size_t length = at < room - 1 ? at : room - 1;
    memcpy(out, text, length);
    out[length] = 0;
}

/* The path a device is opened by, `/dev/input/eventN` */
static void node_path(unsigned int number, char path[32]) {
    node_named("/dev/input/event", number, path, 32);
}

/* The name it has inside that directory, which is what a listing yields. */
static void node_entry(unsigned int number, char name[16]) {
    node_named("event", number, name, 16);
}

/* Twenty milliseconds, spent against the monotonic clock. */
static void rest(void) {
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return;
    for (;;) {
        for (volatile unsigned int spin = 0; spin < 20000; ++spin)
            ;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            return;
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000000000LL +
                          (int64_t)(now.tv_nsec - start.tv_nsec);
        if (elapsed >= 20000000LL)
            return;
    }
}

/* Every device the driver reported has a node, and the node is a character
 * device carrying that device's number. */
static int nodes_are_published(void) {
    for (unsigned int attempt = 0; attempt < 500; ++attempt) {
        bool ready = true;
        int last = 0;
        for (unsigned int number = 0; number < INPUT_DEVICES; ++number) {
            char path[32];
            node_path(number, path);
            struct stat status;
            if (stat(path, &status) != 0) {
                last = errno;
                ready = false;
                break;
            }
            if ((status.st_mode & S_IFMT) != S_IFCHR ||
                status.st_rdev != (dev_t)INPUT_NODE(number)) {
                complain_number("evdev: an event node is not a character "
                                "device with its own number; number",
                                (long)status.st_rdev);
                return 1;
            }
        }
        if (ready)
            return 0;
        if (last != ENOENT)
            break;
        rest();
    }
    complain_number("evdev: an event node is not published; errno", errno);
    return 1;
}

/* The directory holds exactly those names and nothing else. */
static int listing_agrees(void) {
    DIR *directory = opendir("/dev/input");
    if (directory == NULL) {
        complain_number("evdev: /dev/input cannot be listed; errno", errno);
        return 1;
    }
    unsigned int seen[INPUT_DEVICES];
    for (unsigned int index = 0; index < INPUT_DEVICES; ++index)
        seen[index] = 0;
    unsigned int others = 0;
    struct dirent *item;
    while ((item = readdir(directory)) != NULL) {
        const char *name = item->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        bool known = false;
        for (unsigned int number = 0; number < INPUT_DEVICES; ++number) {
            char entry[16];
            node_entry(number, entry);
            if (strcmp(name, entry) == 0) {
                seen[number] = 1;
                known = true;
                break;
            }
        }
        if (!known)
            ++others;
    }
    (void)closedir(directory);
    for (unsigned int number = 0; number < INPUT_DEVICES; ++number) {
        if (!seen[number]) {
            complain("evdev: a device the driver reports has no node");
            return 1;
        }
    }
    if (others != 0) {
        complain_number("evdev: /dev/input holds names no device answers to; "
                        "count",
                        (long)others);
        return 1;
    }
    return 0;
}

/* The class tree, which is the other half of what a program that goes looking
 * for a device reads. */
#define UEVENT_MAX 128U

static int class_tree_agrees(void) {
    struct stat status;
    if (stat("/sys/class/input/event0", &status) != 0 ||
        (status.st_mode & S_IFMT) != S_IFDIR) {
        complain_number("evdev: the keyboard has no class entry; errno", errno);
        return 1;
    }
    static const char expected[] = "DEVNAME=input/event0\nMAJOR=13\nMINOR=64\n";
    char text[UEVENT_MAX + 1];
    int descriptor = open("/sys/class/input/event0/uevent", O_RDONLY);
    if (descriptor < 0) {
        complain_number("evdev: a class entry has no uevent; errno", errno);
        return 1;
    }
    ssize_t taken = read(descriptor, text, UEVENT_MAX);
    (void)close(descriptor);
    text[taken > 0 ? (size_t)taken : 0] = 0;
    if (taken != (ssize_t)(sizeof(expected) - 1) ||
        memcmp(text, expected, sizeof(expected) - 1) != 0) {
        complain("evdev: a class entry's uevent does not name its node");
        return 1;
    }
    /* Where the device is filed, which is how a program that is holding one
     * asks which class it belongs to. */
    static const char subsystem[] = "/sys/bus/input";
    char target[32];
    ssize_t length = readlink("/sys/class/input/event0/subsystem", target,
                              sizeof(target) - 1);
    if (length < 0) {
        complain_number("evdev: a class entry has no subsystem link; errno",
                        errno);
        return 1;
    }
    target[length] = 0;
    if (strcmp(target, subsystem) != 0) {
        complain("evdev: the keyboard is filed under the wrong class");
        return 1;
    }
    /* Both devices, and by name, for the reason the `/dev` listing is read
     * that way: a count is satisfied by the same name twice. */
    DIR *directory = opendir("/sys/class/input");
    if (directory == NULL) {
        complain_number("evdev: the class directory cannot be listed; errno",
                        errno);
        return 1;
    }
    unsigned int seen[INPUT_DEVICES];
    for (unsigned int index = 0; index < INPUT_DEVICES; ++index)
        seen[index] = 0;
    struct dirent *item;
    while ((item = readdir(directory)) != NULL) {
        for (unsigned int number = 0; number < INPUT_DEVICES; ++number) {
            char entry[16];
            node_entry(number, entry);
            if (strcmp(item->d_name, entry) == 0)
                seen[number] = 1;
        }
    }
    (void)closedir(directory);
    for (unsigned int number = 0; number < INPUT_DEVICES; ++number) {
        if (!seen[number]) {
            complain("evdev: a device the server published is not in the "
                     "class tree");
            return 1;
        }
    }
    return 0;
}

/* The questions a program asks about a device it has opened, which is how an
 * input library learns what the device can do before it reads anything from it.
 */
static int questions_are_answered(void) {
    char path[32];
    node_path(KEYBOARD, path);
    int descriptor = open(path, O_RDONLY | O_NONBLOCK);
    if (descriptor < 0) {
        complain_number("evdev: the keyboard node cannot be opened to ask "
                        "about it; errno",
                        errno);
        return 1;
    }
    int result = 1;
    /* The version of the interface, which a program compares against the
     * number its own headers were built with. */
    int version = 0;
    if (ioctl(descriptor, EVIOCGVERSION, &version) != 0 ||
        version != 0x010001) {
        complain_number("evdev: the keyboard reports an unknown interface "
                        "version; errno",
                        errno);
        goto done;
    }
    /* Who it is: the bus and the three identifiers the device gave. An i8042
     * keyboard is on the i8042. */
    struct input_id ids;
    memset(&ids, 0, sizeof(ids));
    if (ioctl(descriptor, EVIOCGID, &ids) != 0 || ids.bustype != BUS_I8042) {
        complain_number("evdev: the keyboard does not name the bus it is on; "
                        "errno",
                        errno);
        goto done;
    }
    /* What it is called, and where it is plugged in. */
    char name[80];
    memset(name, 0, sizeof(name));
    if (ioctl(descriptor, EVIOCGNAME(sizeof(name)), name) != 0 ||
        strcmp(name, "AT Translated Set 2 keyboard") != 0) {
        complain("evdev: the keyboard does not answer with its own name");
        goto done;
    }
    char phys[32];
    memset(phys, 0, sizeof(phys));
    if (ioctl(descriptor, EVIOCGPHYS(sizeof(phys)), phys) != 0 ||
        strcmp(phys, "isa0060/serio0") != 0) {
        complain("evdev: the keyboard does not answer with where it is");
        goto done;
    }
    /* What kinds of event it can report at all. */
    unsigned char types[sizeof(unsigned long) * 2];
    memset(types, 0xff, sizeof(types));
    if (ioctl(descriptor, EVIOCGBIT(0, sizeof(types)), types) != 0) {
        complain_number("evdev: the keyboard does not say what it can report; "
                        "errno",
                        errno);
        goto done;
    }
    if (!(types[EV_SYN / 8] & (1U << (EV_SYN % 8))) ||
        !(types[EV_KEY / 8] & (1U << (EV_KEY % 8))) ||
        (types[EV_REL / 8] & (1U << (EV_REL % 8)))) {
        complain("evdev: the keyboard does not report the event types it has");
        goto done;
    }
    /* Which keys, out of the ones that exist. */
    unsigned char keys[(KEY_MAX / 8) + 1];
    memset(keys, 0xff, sizeof(keys));
    if (ioctl(descriptor, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) != 0 ||
        !(keys[KEY_A / 8] & (1U << (KEY_A % 8)))) {
        complain("evdev: the keyboard does not report the keys it has");
        goto done;
    }
    /* The one that has to *succeed* and be empty. */
    unsigned char relative[sizeof(unsigned long)];
    memset(relative, 0xff, sizeof(relative));
    if (ioctl(descriptor, EVIOCGBIT(EV_REL, sizeof(relative)), relative) != 0) {
        complain_number("evdev: the keyboard refuses to say it has no relative "
                        "axes; errno",
                        errno);
        goto done;
    }
    for (size_t at = 0; at < sizeof(relative); ++at) {
        if (relative[at] != 0) {
            complain("evdev: the keyboard claims a relative axis");
            goto done;
        }
    }
    /* The two the device has no answer for, and the difference between them is
     * the difference between "this device did not say" and "this kernel cannot
     * be asked". */
    char uniq[32];
    memset(uniq, 0, sizeof(uniq));
    if (ioctl(descriptor, EVIOCGUNIQ(sizeof(uniq)), uniq) != -1 ||
        errno != ENOENT) {
        complain_number("evdev: a keyboard with no serial number answered; "
                        "errno",
                        errno);
        goto done;
    }
    unsigned char properties[sizeof(unsigned long)];
    const unsigned char empty[sizeof(properties)] = {0};
    memset(properties, 0xff, sizeof(properties));
    if (ioctl(descriptor, EVIOCGPROP(sizeof(properties)), properties) != 0 ||
        memcmp(properties, empty, sizeof(properties)) != 0) {
        complain("evdev: the keyboard's property bitmap is not empty");
        goto done;
    }
    result = 0;
done:
    (void)close(descriptor);
    return result;
}

/* The mouse, which is the other half of what a description is for: the same
 * questions asked of the device that *does* have relative axes, so that the
 * answer above cannot be "nothing ever has any". */
static int the_pointer_is_described(void) {
    char path[32];
    node_path(KEYBOARD + 1U, path);
    int descriptor = open(path, O_RDONLY | O_NONBLOCK);
    if (descriptor < 0) {
        complain_number("evdev: the pointer node cannot be opened; errno",
                        errno);
        return 1;
    }
    int result = 1;
    char name[80];
    memset(name, 0, sizeof(name));
    if (ioctl(descriptor, EVIOCGNAME(sizeof(name)), name) != 0 ||
        strcmp(name, "PS/2 Generic Mouse") != 0) {
        complain("evdev: the pointer does not answer with its own name");
        goto done;
    }
    unsigned char types[sizeof(unsigned long) * 2];
    memset(types, 0, sizeof(types));
    if (ioctl(descriptor, EVIOCGBIT(0, sizeof(types)), types) != 0 ||
        !(types[EV_REL / 8] & (1U << (EV_REL % 8)))) {
        complain("evdev: the pointer does not report relative movement");
        goto done;
    }
    unsigned char relative[sizeof(unsigned long)];
    memset(relative, 0, sizeof(relative));
    if (ioctl(descriptor, EVIOCGBIT(EV_REL, sizeof(relative)), relative) != 0 ||
        !(relative[REL_X / 8] & (1U << (REL_X % 8))) ||
        !(relative[REL_Y / 8] & (1U << (REL_Y % 8)))) {
        complain("evdev: the pointer does not report the axes it has");
        goto done;
    }
    result = 0;
done:
    (void)close(descriptor);
    return result;
}

/* A read that has nothing to read is `EAGAIN` when the descriptor says so, and
 * a length when it does not. */
static int empty_read_is_not_the_end(void) {
    char path[32];
    node_path(KEYBOARD, path);
    int descriptor = open(path, O_RDONLY | O_NONBLOCK);
    if (descriptor < 0) {
        complain_number("evdev: the keyboard node cannot be opened; errno",
                        errno);
        return 1;
    }
    /* Twice, because the first one is what a program does when it has just
     * opened a device and the second is what it does when a poll said there was
     * something and there was not -- and the second is the one a server that
     * consumed an empty answer would get wrong. */
    for (int attempt = 0; attempt < 2; ++attempt) {
        unsigned char events[EVENT_BYTES];
        ssize_t taken = read(descriptor, events, sizeof(events));
        if (taken < 0 && errno == EAGAIN)
            continue;
        if (taken < 0) {
            complain_number("evdev: a read of an idle keyboard failed; errno",
                            errno);
            (void)close(descriptor);
            return 1;
        }
        complain_number("evdev: a read of an idle keyboard answered with "
                        "bytes, not EAGAIN",
                        (long)taken);
        (void)close(descriptor);
        return 1;
    }
    (void)close(descriptor);
    return 0;
}

/* What a buffer of events says about one key: whether it went down, and whether
 * it came back up. */
static void note_keystroke(const unsigned char *events, ssize_t taken,
                           unsigned int *presses, unsigned int *releases,
                           unsigned int *strangers) {
    for (ssize_t at = 0; at + (ssize_t)EVENT_BYTES <= taken;
         at += (ssize_t)EVENT_BYTES) {
        unsigned short type = 0;
        unsigned short code = 0;
        int value = 0;
        memcpy(&type, events + at + 16, sizeof(type));
        memcpy(&code, events + at + 18, sizeof(code));
        memcpy(&value, events + at + 20, sizeof(value));
        if (type != EV_KEY)
            continue;
        if (code != KEY_A) {
            /* A key nobody pressed. */
            ++*strangers;
            continue;
        }
        /* Counted rather than flagged. */
        if (value == KEY_PRESSED)
            ++*presses;
        else if (value == 0)
            ++*releases;
    }
}

/* The same reading, for the pointer's node. */
static void note_pointer(const unsigned char *events, ssize_t taken,
                         unsigned int *strangers) {
    for (ssize_t at = 0; at + (ssize_t)EVENT_BYTES <= taken;
         at += (ssize_t)EVENT_BYTES) {
        unsigned short type = 0;
        unsigned short code = 0;
        memcpy(&type, events + at + 16, sizeof(type));
        memcpy(&code, events + at + 18, sizeof(code));
        if (type != EV_KEY)
            continue;
        if (code != BTN_LEFT && code != BTN_RIGHT && code != BTN_MIDDLE)
            ++*strangers;
    }
}

/* The waiting read, which is what the host's keypress answers -- both ends of
 * the keystroke, and not only the end that goes down. */
/* A second reader, on the machine's other input device. */
static void start_second_reader(void) {
    char path[32];
    node_path(INPUT_DEVICES - 1u, path);
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0)
        return;
    if (fork() != 0)
        return;
    static unsigned char sink[EVENT_BYTES * EVENT_LIMIT];
    for (;;) {
        ssize_t taken = read(descriptor, sink, sizeof(sink));
        /* A read that failed for a reason other than a signal is one that will
         * go on failing, and a reader that spun on it would be a check that
         * starved the machine it is measuring. */
        if (taken < 0 && errno != EINTR)
            _exit(0);
    }
}

/* A second reader of the *same* node, which is the case this model exists for.
 */
static pid_t start_shared_reader(int descriptor) {
    pid_t child = fork();
    if (child != 0)
        return child;
    unsigned char events[EVENT_BYTES * EVENT_LIMIT];
    unsigned int presses = 0;
    unsigned int releases = 0;
    unsigned int strangers = 0;
    /* Bounded, and bounded the same way the parent's wait is: a reader that
     * waited forever for a release that is never coming would be a hung machine
     * rather than a reported fault, and the parent waits for this one. */
    for (int attempt = 0; attempt < 50 && releases == 0; ++attempt) {
        struct pollfd waiting = {.fd = descriptor, .events = POLLIN};
        if (poll(&waiting, 1, 100) <= 0)
            continue;
        ssize_t taken = read(descriptor, events, sizeof(events));
        if (taken > 0)
            note_keystroke(events, taken, &presses, &releases, &strangers);
    }
    /* One line either way, so that a run where the second reader was handed
     * nothing is a line the host can point at rather than a silence it has to
     * interpret. */
    if (presses == 1 && releases == 1 && strangers == 0) {
        const char seen[] =
            "evdev: the node's second reader was handed the same keystroke";
        complain(seen);
    } else if (presses == 0) {
        complain("evdev: the node's second reader was handed nothing at all");
    } else {
        complain_number("evdev: the node's second reader was handed the wrong "
                        "number of presses; presses",
                        (long)presses);
        complain_number("evdev: and the wrong number of releases; releases",
                        (long)releases);
    }
    _exit(0);
}

static int a_press_arrives(void) {
    char path[32];
    node_path(KEYBOARD, path);
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) {
        complain_number("evdev: the keyboard node cannot be opened to wait on; "
                        "errno",
                        errno);
        return 1;
    }
    /* The other reader is started before the key is pressed rather than after:
     * a read has to be outstanding on the pointer while the keyboard's is, and
     * one started afterwards would be a second read that arrived too late to be
     * the case being asked about. */
    start_second_reader();
    /* And a second reader of this very node, for the reason
     * `start_shared_reader` gives: it must be handed the keystroke too, and the
     * check below -- one press and one release and not merely one of each -- is
     * what says the parent was handed it as well rather than instead. */
    int shared = open(path, O_RDONLY);
    if (shared < 0) {
        complain_number("evdev: the keyboard node cannot be opened a second "
                        "time; errno",
                        errno);
        (void)close(descriptor);
        return 1;
    }
    pid_t shared_child = start_shared_reader(shared);
    /* The marker the host waits for before it presses the key. */
    const char ready[] = "evdev: reading, press a key";
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    unsigned char events[EVENT_BYTES * EVENT_LIMIT];
    ssize_t taken = read(descriptor, events, sizeof(events));
    if (taken < 0) {
        complain_number("evdev: a keyboard that was pressed read nothing; "
                        "errno",
                        errno);
        (void)close(descriptor);
        return 1;
    }
    if (taken % (ssize_t)EVENT_BYTES != 0) {
        complain_number("evdev: a read ended inside an event; bytes",
                        (long)taken);
        (void)close(descriptor);
        return 1;
    }
    unsigned int presses = 0;
    unsigned int releases = 0;
    unsigned int strangers = 0;
    note_keystroke(events, taken, &presses, &releases, &strangers);
    /* The pointer's node as well, and non-blocking: what is being asked of it
     * is not whether the pointer works -- that is the other check's subject --
     * but whether anything arrives on it that no pointer made. */
    char other[32];
    node_path(INPUT_DEVICES - 1u, other);
    int pointer = open(other, O_RDONLY | O_NONBLOCK);
    unsigned int pointer_strangers = 0;
    if (pointer >= 0) {
        ssize_t more = read(pointer, events, sizeof(events));
        if (more > 0)
            note_pointer(events, more, &pointer_strangers);
    }
    /* The host presses as soon as it reads the marker printed above, and a
     * keystroke's two events follow each other within microseconds -- but they
     * are two events, and the read that answered the first is not obliged to
     * have the second in it. */
    for (int attempt = 0; attempt < 50 && releases == 0; ++attempt) {
        struct pollfd waiting = {.fd = descriptor, .events = POLLIN};
        if (poll(&waiting, 1, 100) <= 0)
            continue;
        ssize_t more = read(descriptor, events, sizeof(events));
        if (more > 0)
            note_keystroke(events, more, &presses, &releases, &strangers);
        /* The pointer is drained on the same turn round, so that both devices
         * are being read while the key is arriving -- which is the state a
         * compositor is always in and this check used never to be. */
        if (pointer >= 0) {
            ssize_t seen = read(pointer, events, sizeof(events));
            if (seen > 0)
                note_pointer(events, seen, &pointer_strangers);
        }
    }
    (void)close(descriptor);
    /* And the second reader is waited for -- that one and not the pointer's,
     * which is still reading and has no intention of stopping -- so that its
     * line is in the log before the marker at the end of this program rather
     * than after it: what the host reads as the end of the check would
     * otherwise be a moment somewhere in the middle of it. */
    if (shared_child > 0)
        (void)waitpid(shared_child, NULL, 0);
    (void)close(shared);
    if (pointer >= 0)
        (void)close(pointer);
    /* Asked before anything else, because a stranger is not a keystroke that
     * went wrong -- it is an event the machine invented, and the counts below
     * would be read as "the key arrived" while the node was also carrying keys
     * nobody pressed. */
    if (strangers != 0 || pointer_strangers != 0) {
        complain_number("evdev: keys nobody pressed came out of the keyboard; "
                        "strangers",
                        (long)strangers);
        complain_number("evdev: and buttons nobody pressed came out of the "
                        "pointer; strangers",
                        (long)pointer_strangers);
        return 1;
    }
    if (presses == 0) {
        complain("evdev: the keyboard was pressed and no KEY_A press came "
                 "back");
        return 1;
    }
    if (releases == 0) {
        complain("evdev: the key went down and no release came back");
        return 1;
    }
    /* One press and one release, and not merely one of each. */
    if (presses != 1 || releases != 1) {
        complain_number("evdev: one key was pressed once and the presses read "
                        "back were not one; presses",
                        (long)presses);
        complain_number("evdev: and the releases read back were not one; "
                        "releases",
                        (long)releases);
        return 1;
    }
    return 0;
}

static int check_revoke(void) {
    char path[32];
    node_path(KEYBOARD, path);
    int revoked = open(path, O_RDONLY | O_NONBLOCK);
    if (revoked < 0)
        return 1;
    int alias = dup(revoked);
    int separate = open(path, O_RDONLY | O_NONBLOCK);
    struct input_event event;
    struct pollfd watched = {.fd = alias, .events = POLLIN};
    int version;
    bool passed = alias >= 0 && separate >= 0 &&
                  ioctl(revoked, EVIOCREVOKE, (void *)0) == 0 &&
                  read(alias, &event, sizeof(event)) == -1 && errno == ENODEV &&
                  poll(&watched, 1, 0) == 1 &&
                  (watched.revents & POLLHUP) != 0 &&
                  ioctl(separate, EVIOCGVERSION, &version) == 0;
    (void)close(revoked);
    if (alias >= 0)
        (void)close(alias);
    if (separate >= 0)
        (void)close(separate);
    if (!passed)
        complain("evdev: revoke did not isolate the open description");
    return passed ? 0 : 1;
}

int main(void) {
    if (nodes_are_published() != 0)
        return 1;
    if (listing_agrees() != 0)
        return 1;
    if (class_tree_agrees() != 0)
        return 1;
    if (questions_are_answered() != 0)
        return 1;
    if (the_pointer_is_described() != 0)
        return 1;
    if (check_revoke() != 0)
        return 1;

    const char named[] = "evdev: two devices, at /dev/input/event0 and "
                         "/dev/input/event1";
    (void)aether_log_print(AETHER_LOG_INFO, named, sizeof(named) - 1);

    if (empty_read_is_not_the_end() != 0)
        return 1;
    if (a_press_arrives() != 0)
        return 1;

    const char success[] =
        "evdev: the event nodes are published and a keystroke is read from one";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    /* The check is over and the machine is not. */
    char path[32];
    node_path(KEYBOARD, path);
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0)
        return 1;
    unsigned char one[EVENT_BYTES];
    (void)read(descriptor, one, sizeof(one));
    return 0;
}
