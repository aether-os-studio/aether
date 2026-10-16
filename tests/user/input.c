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

/* A memory object is made and mapped in pages, so a mapping length that is not
 * a multiple is a mapping that has to be rounded somewhere. */
#define PAGE_SIZE 4096U
#define REPLY_QUEUE_CAPACITY 8U
#define REPLY_TIMEOUT_NS INT64_C(5000000000)
/* How many devices this program will walk before it decides the count is
 * nonsense. */
#define DEVICE_LIMIT 8U
#define READ_LIMIT 64U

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
struct answer {
    struct aether_input_control control;
    aether_handle_t capability;
};

/* Sends one request and waits for its answer. */
static int ask(aether_handle_t endpoint, aether_handle_t reply, uint64_t queue,
               uint64_t mapping, uint32_t operation, uint32_t device,
               uint64_t length, uint64_t cookie, struct answer *out) {
    int result = aether_input_request(endpoint, reply, operation, device,
                                      length, cookie);
    if (result != AETHER_OK)
        return result;
    uint64_t deadline =
        (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + REPLY_TIMEOUT_NS);
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive(
            queue, (const struct aether_queue_header *)mapping, &completion,
            &capability);
        if (result == AETHER_OK) {
            if (completion.cookie != cookie) {
                /* Not this one. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                continue;
            }
            result = aether_input_decode(&completion, &out->control);
            out->capability = capability;
            return result;
        }
        if (result != AETHER_BUSY)
            return result;
        result = aether_queue_wait(
            queue, (const struct aether_queue_header *)mapping, deadline);
        if (result != AETHER_OK)
            return result;
    }
}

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

/* Asks one device what it is, and maps what comes back. */
static int describe(aether_handle_t endpoint, aether_handle_t reply,
                    uint64_t queue, uint64_t mapping, uint32_t device,
                    uint64_t cookie, struct aether_input_device *out) {
    struct answer answer;
    int result = ask(endpoint, reply, queue, mapping, AETHER_INPUT_DESCRIBE,
                     device, 0, cookie, &answer);
    if (result != AETHER_OK) {
        say("input: describe: no answer arrived\n");
        signed_value("input: describe: result ", result);
        return result;
    }
    if (answer.control.status != AETHER_OK) {
        say("input: describe: the driver returned a status\n");
        signed_value("input: describe: status ", answer.control.status);
        return answer.control.status;
    }
    if (answer.control.length != sizeof(*out)) {
        say("input: describe: the description was the wrong size\n");
        value("input: describe: bytes ", answer.control.length);
        value("input: describe: expected ", sizeof(*out));
        if (answer.capability != 0)
            (void)aether_destroy_handle(answer.capability);
        return AETHER_INVALID;
    }
    if (answer.capability == 0) {
        say("input: describe: the description came with no memory\n");
        return AETHER_FAULT;
    }
    uint64_t length = sizeof(*out);
    int64_t window =
        aether_map_any(0, (uint64_t)answer.capability, 0,
                       (length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1),
                       AETHER_PROT_READ);
    if (window < 0) {
        say("input: describe: the description would not map\n");
        signed_value("input: describe: map result ", window);
        (void)aether_destroy_handle(answer.capability);
        return (int)window;
    }
    memcpy(out, (const void *)(uintptr_t)window, sizeof(*out));
    (void)aether_unmap(0, (uint64_t)window,
                       (length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
    (void)aether_destroy_handle(answer.capability);
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "input/0", REPLY_TIMEOUT_NS);
    if (endpoint < 0)
        return (int)endpoint;
    int64_t queue = aether_queue_create(REPLY_QUEUE_CAPACITY);
    if (queue < 0)
        return (int)queue;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    if (address < 0)
        return (int)address;
    int64_t channel = aether_channel_create((uint64_t)queue);
    if (channel < 0)
        return (int)channel;
    aether_handle_t reply = (aether_handle_t)channel;
    uint64_t mapping = (uint64_t)address;
    uint64_t cookie = 1;

    struct answer counted;
    int result = ask((aether_handle_t)endpoint, reply, (uint64_t)queue, mapping,
                     AETHER_INPUT_COUNT, 0, 0, ++cookie, &counted);
    if (result != AETHER_OK || counted.control.status != AETHER_OK) {
        say("input: the driver would not say how many devices it has\n");
        return AETHER_FAULT;
    }
    uint64_t devices = counted.control.length;
    value("input: devices ", devices);
    if (devices == 0 || devices > DEVICE_LIMIT) {
        say("input: the driver reported a device count that is not one\n");
        return AETHER_FAULT;
    }

    /* Asked twice, before anything else is, because a service that answers the
     * first question and then forgets how is a service that only looks like it
     * works -- and this is the cheapest place to find that out. */
    struct answer again;
    result = ask((aether_handle_t)endpoint, reply, (uint64_t)queue, mapping,
                 AETHER_INPUT_COUNT, 0, 0, ++cookie, &again);
    if (result != AETHER_OK || again.control.length != devices) {
        say("input: the second count answered differently\n");
        signed_value("input: the second count result ", result);
        return AETHER_FAULT;
    }

    /* Which device is which, decided by what each one says it can do rather
     * than by the order it came in. */
    int keyboard = -1;
    int mouse = -1;
    for (uint32_t device = 0; device < devices; ++device) {
        struct aether_input_device described;
        result = describe((aether_handle_t)endpoint, reply, (uint64_t)queue,
                          mapping, device, ++cookie, &described);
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

    /* And the read. */
    /* Both devices are read, turn and turn about, because which one has
     * anything to say is the check's business and not this program's: the
     * keyboard check presses a key and the mouse check moves the pointer, and a
     * client that only ever asked the keyboard would sit here until its
     * deadline in the second of those while the machine moved a pointer nobody
     * was listening to. */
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
        for (int which = 0; which < 2; ++which) {
            if (which == 0 ? keyboard < 0 : mouse < 0)
                continue;
            struct answer read;
            result = ask((aether_handle_t)endpoint, reply, (uint64_t)queue,
                         mapping, AETHER_INPUT_READ,
                         (uint32_t)(which == 0 ? keyboard : mouse), READ_LIMIT,
                         ++cookie, &read);
            if (result != AETHER_OK || read.control.status != AETHER_OK) {
                say("input: the driver would not be read from\n");
                return AETHER_FAULT;
            }
            if (read.control.length == 0) {
                /* Nothing yet, which is an answer and not a failure. */
                if (read.capability != 0) {
                    say("input: an empty read came with memory\n");
                    return AETHER_FAULT;
                }
                continue;
            }
            if (read.control.length > READ_LIMIT) {
                say("input: the driver returned more events than were asked "
                    "for\n");
                return AETHER_FAULT;
            }
            if (read.capability == 0) {
                say("input: a read returned events with no memory to hold "
                    "them\n");
                return AETHER_FAULT;
            }
            uint64_t bytes =
                read.control.length * sizeof(struct aether_input_event);
            int64_t window = aether_map_any(0, (uint64_t)read.capability, 0,
                                            (bytes + PAGE_SIZE - 1) &
                                                ~(uint64_t)(PAGE_SIZE - 1),
                                            AETHER_PROT_READ);
            if (window < 0) {
                (void)aether_destroy_handle(read.capability);
                return (int)window;
            }
            const struct aether_input_event *events =
                (const void *)(uintptr_t)window;
            for (uint64_t index = 0; index < read.control.length; ++index) {
                if (events[index].type == EV_KEY &&
                    events[index].code == KEY_A && events[index].value == 1)
                    saw_key = true;
                /* A key with no report boundary after it is a key a compositor
                 * hands on before the rest of its report has arrived, which is
                 * the bug evdev's SYN_REPORT exists to make impossible. */
                if (saw_key && events[index].type == EV_SYN &&
                    events[index].code == SYN_REPORT)
                    saw_sync = true;
                /* The pointer's one number, taken as it comes. */
                if (events[index].type == EV_REL &&
                    events[index].code == REL_X && events[index].value != 0)
                    moved = events[index].value;
                /* The wheel, taken the same way and for the same reason: its
                 * sign is the claim. */
                if (events[index].type == EV_REL &&
                    events[index].code == REL_WHEEL && events[index].value != 0)
                    wheel = events[index].value;
            }
            (void)aether_unmap(0, (uint64_t)window,
                               (bytes + PAGE_SIZE - 1) &
                                   ~(uint64_t)(PAGE_SIZE - 1));
            (void)aether_destroy_handle(read.capability);
            complete = saw_key && saw_sync && moved != 0 && wheel != 0;
            enough = all ? complete : (saw_key || moved != 0 || wheel != 0);
            if (enough)
                break;
        }
    }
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
