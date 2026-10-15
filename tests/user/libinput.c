/* The input library check: the keyboard and the mouse as the library a
 * compositor reads them through finds them. */

#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <libinput.h>
#include <libudev.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* The seat a compositor asks libinput to watch. */
static const char seat[] = "seat0";

/* How long to wait for the devices to appear, and how long to wait for the key.
 */
#define DISCOVERY_LIMIT_MS 5000
#define PRESS_LIMIT_MS 30000

/* Whether the devices have been described yet, and what they turned out to be.
 */
struct found {
    unsigned devices;
    unsigned keyboards;
    unsigned pointers;
    /* The library's own name for each device, kept so that what was found can
     * be printed rather than only counted. */
    char names[4][128];
};

static long monotonic_ms(void) {
    return (long)((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) / 1000000U);
}

/* Which of the three things this program waits for. */
enum waited {
    WAIT_DEVICES,
    WAIT_PRESS,
    WAIT_RELEASE,
};

/* The one call a compositor has to write for libinput: how to open a device. */
static int open_restricted(const char *path, int flags, void *user) {
    (void)user;
    int descriptor = open(path, flags);
    return descriptor < 0 ? -errno : descriptor;
}

static void close_restricted(int descriptor, void *user) {
    (void)user;
    (void)close(descriptor);
}

/* Everything the library says about its own work, put where the check log can
 * read it. */
static void describe_log(struct libinput *context,
                         enum libinput_log_priority priority,
                         const char *format, va_list args) {
    (void)context;
    /* The library's own numbers for these, which are spaced by ten rather than
     * counted from zero -- so they are matched by name and not used to index
     * anything. */
    const char *word = "?";
    switch (priority) {
    case LIBINPUT_LOG_PRIORITY_ERROR:
        word = "error";
        break;
    case LIBINPUT_LOG_PRIORITY_INFO:
        word = "info";
        break;
    case LIBINPUT_LOG_PRIORITY_DEBUG:
        word = "debug";
        break;
    }
    char text[512];
    int used = vsnprintf(text, sizeof(text), format, args);
    if (used < 0)
        return;
    fprintf(stderr, "libinput: %s: %s", word, text);
    fflush(stderr);
}

static const struct libinput_interface interface = {
    .open_restricted = open_restricted,
    .close_restricted = close_restricted,
};

/* What libinput says a device is, printed as it is found. */
static void describe_device(struct libinput_device *device,
                            struct found *seen) {
    const char *system = libinput_device_get_sysname(device);
    const char *name = libinput_device_get_name(device);
    bool keyboard =
        libinput_device_has_capability(device, LIBINPUT_DEVICE_CAP_KEYBOARD);
    bool pointer =
        libinput_device_has_capability(device, LIBINPUT_DEVICE_CAP_POINTER);
    if (keyboard)
        ++seen->keyboards;
    if (pointer)
        ++seen->pointers;
    if (seen->devices < 4) {
        snprintf(seen->names[seen->devices], sizeof(seen->names[0]),
                 "%s \"%s\"", system != NULL ? system : "?",
                 name != NULL ? name : "?");
    }
    ++seen->devices;
    printf("libinput: /dev/%s is \"%s\", keyboard=%s pointer=%s\n",
           system != NULL ? system : "?", name != NULL ? name : "?",
           keyboard ? "yes" : "no", pointer ? "yes" : "no");
    fflush(stdout);
}

/* Everything libinput has to say right now, taken out of it. */
static void drain(struct libinput *context, struct found *seen, bool *pressed,
                  bool *released, int *key) {
    if (libinput_dispatch(context) != 0) {
        printf("libinput: the library could not be dispatched to; errno %d\n",
               errno);
        fflush(stdout);
        return;
    }
    for (;;) {
        struct libinput_event *event = libinput_get_event(context);
        if (event == NULL)
            return;
        switch (libinput_event_get_type(event)) {
        case LIBINPUT_EVENT_DEVICE_ADDED: {
            struct libinput_device *device = libinput_event_get_device(event);
            if (seen != NULL)
                describe_device(device, seen);
            break;
        }
        case LIBINPUT_EVENT_KEYBOARD_KEY: {
            struct libinput_event_keyboard *keyboard =
                libinput_event_get_keyboard_event(event);
            if (keyboard != NULL) {
                enum libinput_key_state state =
                    libinput_event_keyboard_get_key_state(keyboard);
                *key = (int)libinput_event_keyboard_get_key(keyboard);
                if (state == LIBINPUT_KEY_STATE_PRESSED)
                    *pressed = true;
                else
                    *released = true;
            }
            break;
        }
        default:
            /* Motion, button presses, the device removals: everything else the
             * library reports. */
            break;
        }
        libinput_event_destroy(event);
    }
}

/* The descriptors libinput watches, waited on until either something happens or
 * the deadline passes. */
static bool wait_for_event(struct libinput *context, struct found *seen,
                           bool *pressed, bool *released, int *key,
                           long deadline, enum waited for_devices) {
    for (;;) {
        drain(context, seen, pressed, released, key);
        bool arrived = for_devices == WAIT_DEVICES ? seen->devices != 0
                       : for_devices == WAIT_PRESS ? *pressed
                                                   : *released;
        if (arrived)
            return true;
        long now = monotonic_ms();
        if (now >= deadline)
            return false;
        struct pollfd waiting = {.fd = libinput_get_fd(context),
                                 .events = POLLIN};
        int left = (int)(deadline - now);
        int ready = poll(&waiting, 1, left);
        if (ready < 0 && errno != EINTR) {
            printf("libinput: waiting on the library failed; errno %d\n",
                   errno);
            fflush(stdout);
            return false;
        }
    }
}

int main(void) {
    struct udev *udev = udev_new();
    if (udev == NULL) {
        printf("libinput: udev could not be reached\n");
        return 1;
    }
    struct libinput *context =
        libinput_udev_create_context(&interface, NULL, udev);
    if (context == NULL) {
        printf("libinput: no input library could be made over udev\n");
        return 1;
    }
    /* Before the seat is assigned, because assigning it is what starts the
     * walk over `/sys` and every line worth having is printed during it. */
    libinput_log_set_handler(context, describe_log);
    libinput_log_set_priority(context, LIBINPUT_LOG_PRIORITY_DEBUG);

    /* The seat is what makes libinput look at the devices: a context made over
     * udev has none until one is assigned, and assigning it is what runs the
     * walk over `/sys` and tells the library what is there. */
    if (libinput_udev_assign_seat(context, seat) != 0) {
        printf("libinput: the library would not take seat %s\n", seat);
        return 1;
    }

    struct found seen = {0};
    bool pressed = false;
    bool released = false;
    int key = -1;
    if (!wait_for_event(context, &seen, &pressed, &released, &key,
                        monotonic_ms() + DISCOVERY_LIMIT_MS, WAIT_DEVICES)) {
        printf("libinput: the library found no device to read\n");
        return 1;
    }

    printf("libinput: found %u devices: %s, %s\n", seen.devices, seen.names[0],
           seen.names[1]);
    fflush(stdout);
    /* Both halves of the claim about the machine, and both are needed: a
     * library that found the keyboard and called it a pointer would pass a
     * check that only counted devices, and a machine with two keyboards and no
     * mouse would pass a check that only asked for one of each. */
    if (seen.devices != 2 || seen.keyboards != 1 || seen.pointers != 1) {
        printf("libinput: the machine has a keyboard and a mouse; the library "
               "reported %u devices, %u keyboards and %u pointers\n",
               seen.devices, seen.keyboards, seen.pointers);
        return 1;
    }

    /* The marker the runner waits for before it presses the key, printed before
     * the read rather than after it: a read that never returns is the failure
     * this has to be able to tell from a machine whose key was never pressed.
     */
    const char ready[] = "libinput: reading, press a key";
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    fflush(stdout);

    pressed = false;
    if (!wait_for_event(context, NULL, &pressed, &released, &key,
                        monotonic_ms() + PRESS_LIMIT_MS, WAIT_PRESS)) {
        printf("libinput: a keyboard that was pressed reported nothing\n");
        return 1;
    }
    /* 30 is evdev's `KEY_A`, which is what the machine's scancode table turns
     * the letter the runner types into. */
    if (key != 30) {
        printf("libinput: the key that arrived was %d, not KEY_A\n", key);
        return 1;
    }

    /* And the other edge, which this check used not to ask for. */
    released = false;
    if (!wait_for_event(context, NULL, &pressed, &released, &key,
                        monotonic_ms() + PRESS_LIMIT_MS, WAIT_RELEASE)) {
        printf("libinput: the key went down and no release came back\n");
        return 1;
    }
    if (key != 30) {
        printf("libinput: the release that arrived was for key %d, not KEY_A\n",
               key);
        return 1;
    }

    /* No apostrophe in this line, and that is deliberate: the runner passes the
     * marker it waits for into a shell command inside single quotes, so a
     * possessive here would close that quote and make every other argument on
     * the line part of the marker. */
    const char success[] =
        "libinput: the input library found the keyboard and mouse on this "
        "machine, and read a keystroke from the keyboard";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    fflush(stdout);

    /* The check is over and the machine is not. */
    for (;;) {
        pressed = false;
        released = false;
        (void)wait_for_event(context, NULL, &pressed, &released, &key,
                             monotonic_ms() + PRESS_LIMIT_MS, WAIT_PRESS);
    }
}
