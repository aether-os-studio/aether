/* What an input stack asks the machine before it can use a keyboard. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/input.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

/* evdev's own numbers, because the protocol carries evdev's numbers and a
 * client that re-spelled them would be translating on a path whose whole point
 * is that no translation happens. */
#define EV_SYN 0U
#define EV_KEY 1U
#define EV_REL 2U
#define SYN_REPORT 0U
#define REL_X 0U
#define REL_WHEEL 8U
#define KEY_A 30U
#define BTN_LEFT 0x110U

#define REPLY_TIMEOUT_NS INT64_C(5000000000)

static void say(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

static void value(const char *name, uint64_t number) {
    char line[96];
    size_t at = 0;
    while (*name != '\0')
        line[at++] = *name++;
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (number % 10));
        number /= 10;
    } while (number != 0);
    while (count != 0)
        line[at++] = digits[--count];
    line[at++] = '\n';
    (void)aether_log_print(AETHER_LOG_INFO, line, at);
}

static void signed_value(const char *name, int64_t number) {
    char line[96];
    size_t at = 0;
    while (*name != '\0')
        line[at++] = *name++;
    bool negative = number < 0;
    uint64_t magnitude =
        negative ? (uint64_t)(-(number + 1)) + 1U : (uint64_t)number;
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (magnitude % 10));
        magnitude /= 10;
    } while (magnitude != 0);
    if (negative)
        line[at++] = '-';
    while (count != 0)
        line[at++] = digits[--count];
    line[at++] = '\n';
    (void)aether_log_print(AETHER_LOG_INFO, line, at);
}

/* One answer, and the memory it may have come with. */
static bool has_bit(const uint32_t *bits, uint32_t index) {
    return (bits[index / 32U] & (1U << (index % 32U))) != 0;
}

/* The boot asks for one device's event or for all at once: one boot proving
 * the keyboard, the pointer and its wheel each reached a client. */
static bool asked_for_all(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->argument_count != 2)
        return false;
    const char *const *arguments = (const void *)bootstrap->argv;
    const char *left = arguments[1];
    const char *right = "all";
    while (*left != '\0' && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    struct device_session input;
    int result = device_connect(&input, bootstrap->endpoint, "input/0",
                                AETHER_INPUT_VERSION, AETHER_INPUT_EVENTS, 0);
    if (result) {
        signed_value("input: connect failed ", result);
        return result;
    }
    struct device_lane *events;
    result =
        device_attach(&input, 0, DEVICE_FROM_DRIVER, AETHER_PAGE_SIZE, &events);
    if (result) {
        signed_value("input: attach failed ", result);
        return result;
    }
    struct device_rpc count = {.method = AETHER_INPUT_COUNT};
    result = device_control(&input, &count);
    if (result) {
        signed_value("input: count failed ", result);
        return result;
    }
    uint64_t devices = count.arg[0];
    value("input: devices ", devices);
    if (!devices || devices > INT32_MAX || device_control(&input, &count) ||
        count.arg[0] != devices)
        return AETHER_FAULT;

    /* Which device is which, decided by what each one says it can do rather
     * than by the order it came in. */
    int keyboard = -1;
    int mouse = -1;
    for (uint32_t device = 0; device < devices; ++device) {
        struct aether_input_device described;
        result = input_describe(&input, device, &described);
        if (result != AETHER_OK) {
            say("input: a device would not describe itself\n");
            return result;
        }
        /* Every device has to say what it is and where it is plugged in. */
        if (described.name[0] == '\0' || described.phys[0] == '\0') {
            say("input: a device did not say what it is\n");
            return AETHER_FAULT;
        }
        if (!has_bit(described.evbits, EV_KEY)) {
            say("input: a device claims to report no keys\n");
            return AETHER_FAULT;
        }
        if (has_bit(described.keybits, KEY_A) &&
            !has_bit(described.relbits, REL_X)) {
            if (keyboard >= 0) {
                say("input: two devices claim to be the keyboard\n");
                return AETHER_FAULT;
            }
            keyboard = (int)device;
        }
        if (has_bit(described.relbits, REL_X)) {
            if (!has_bit(described.keybits, BTN_LEFT)) {
                say("input: a pointer that has no buttons\n");
                return AETHER_FAULT;
            }
            mouse = (int)device;
        }
    }
    if (keyboard < 0) {
        say("input: no device claimed the key the check presses\n");
        return AETHER_FAULT;
    }
    value("input: devices that are pointers ", (uint64_t)(mouse >= 0));
    value("input: devices that are keyboards ", 1);

    say("input: subscription ready");
    bool saw_key = false;
    bool saw_sync = false;
    int64_t moved = 0;
    /* The wheel, which is the pointer's third number and the one a driver can
     * leave out without anything else looking wrong: a mouse whose packets are
     * read as three bytes never reports one at all, and the check that moved
     * the wheel then waits for something that is not coming. */
    int64_t wheel = 0;
    /* One boot that presses a key, moves the pointer and turns the wheel asks
     * for all three; one that asks for a single event stops at the first. */
    bool all = asked_for_all(bootstrap);
    bool complete = saw_key && saw_sync && moved != 0 && wheel != 0;
    bool enough = all ? complete : (saw_key || moved != 0 || wheel != 0);
    uint64_t deadline =
        (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + REPLY_TIMEOUT_NS);
    while (!enough &&
           aether_clock(AETHER_CLOCK_MONOTONIC) < (int64_t)deadline) {
        void *data;
        size_t size;
        result = device_span(events, &data, &size);
        if (result == AETHER_BUSY) {
            result = device_wait(events, deadline);
            if (result)
                return result;
            continue;
        }
        if (result || size % sizeof(struct aether_input_sample))
            return AETHER_INVALID;
        const struct aether_input_sample *samples = data;
        for (size_t i = 0; i < size / sizeof(*samples); ++i) {
            const struct aether_input_event *event = &samples[i].event;
            if (samples[i].flags || samples[i].device >= devices)
                return AETHER_FAULT;
            if (samples[i].device == (uint32_t)keyboard) {
                if (event->type == EV_KEY && event->code == KEY_A &&
                    event->value == 1)
                    saw_key = true;
                if (saw_key && event->type == EV_SYN &&
                    event->code == SYN_REPORT)
                    saw_sync = true;
            }
            if (samples[i].device == (uint32_t)mouse && event->type == EV_REL &&
                event->value) {
                if (event->code == REL_X)
                    moved = event->value;
                if (event->code == REL_WHEEL)
                    wheel = event->value;
            }
        }
        if (device_advance(events, size))
            return AETHER_INVALID;
        complete = saw_key && saw_sync && moved != 0 && wheel != 0;
        enough = all ? complete
                     : ((saw_key && saw_sync) || moved != 0 || wheel != 0);
    }
    device_disconnect(&input);
    /* Whichever arrived is what this program has to say. */
    if (all) {
        if (moved == 0 || wheel == 0) {
            say("input: the pointer or its wheel stayed silent\n");
            return AETHER_TIMED_OUT;
        }
        if (!saw_key) {
            say("input: nothing came out of the keyboard\n");
            return AETHER_TIMED_OUT;
        }
        if (!saw_sync) {
            say("input: the keystroke arrived with no report boundary\n");
            return AETHER_FAULT;
        }
        signed_value("input: the pointer moved, x ", moved);
        signed_value("input: the wheel turned, ", wheel);
        say("input: a client read a keystroke through the protocol\n");
        return AETHER_OK;
    }
    if (moved != 0) {
        signed_value("input: the pointer moved, x ", moved);
        return AETHER_OK;
    }
    if (wheel != 0) {
        signed_value("input: the wheel turned, ", wheel);
        return AETHER_OK;
    }
    if (!saw_key) {
        say("input: nothing came out of the driver\n");
        return AETHER_TIMED_OUT;
    }
    if (!saw_sync) {
        say("input: the keystroke arrived with no report boundary\n");
        return AETHER_FAULT;
    }
    say("input: a client read a keystroke through the protocol\n");
    return AETHER_OK;
}
