#include "terminal.h"
#include <aether/string.h>
#include <aether/ipc.h>
#include <aether/syscall.h>

#define INPUT_CAPACITY 4096U
#define OUTPUT_CAPACITY 8192U
#define INPUT_END 0x100U
#define INPUT_EOF 0x200U
#define EVENT_CAPACITY 32U

_Static_assert(sizeof(struct aether_terminal) == 64, "terminal protocol ABI");
_Static_assert(sizeof(struct aether_terminal_route) == 64,
               "terminal route ABI");
_Static_assert(sizeof(struct aether_terminal_event) == 64,
               "terminal event ABI");

static struct aether_terminal settings;
static uint16_t input[INPUT_CAPACITY];
static size_t input_head;
static size_t input_count;
static uint64_t input_epoch;
static unsigned char editing[INPUT_CAPACITY];
static unsigned char edit_width[INPUT_CAPACITY];
static size_t edit_count;
static unsigned char output[OUTPUT_CAPACITY];
static size_t output_head;
static size_t output_count;
static size_t output_column;
static bool output_held;
/* Whether output is being thrown away by `^O`, and whether the character about
 * to be typed is to be taken as it is by `^V`. */
static bool discarding;
static bool literal;
static bool input_crowded;
static const struct aether_terminal_route *route;
static const struct aether_terminal_process *processes;
static uint32_t process_count;
static aether_handle_t event_channel;
static struct aether_terminal_event events[EVENT_CAPACITY];
static size_t event_head;
static size_t event_count;

static bool route_snapshot(struct aether_terminal_event *event) {
    if (route == NULL)
        return true;
    uint64_t sequence =
        atomic_load_explicit(&route->sequence, memory_order_acquire);
    if ((sequence & 1) != 0)
        return false;
    event->epoch = atomic_load_explicit(&route->epoch, memory_order_relaxed);
    event->session =
        atomic_load_explicit(&route->session, memory_order_relaxed);
    event->group =
        atomic_load_explicit(&route->foreground, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    return sequence ==
           atomic_load_explicit(&route->sequence, memory_order_acquire);
}

int terminal_bind(const struct aether_terminal_route *view, size_t length,
                  aether_handle_t channel) {
    if (route != NULL)
        return AETHER_BUSY;
    if (view->version != AETHER_TERMINAL_ROUTE_VERSION ||
        view->size != length || length < sizeof(*view) ||
        view->process_size != sizeof(struct aether_terminal_process) ||
        view->process_offset < sizeof(*view) ||
        view->process_offset % _Alignof(struct aether_terminal_process) != 0 ||
        view->process_offset > length || view->process_count == 0 ||
        view->process_count >
            (length - view->process_offset) / view->process_size)
        return AETHER_INVALID;
    for (size_t index = 0; index < 2; ++index)
        if (view->reserved[index] != 0)
            return AETHER_INVALID;
    route = view;
    processes =
        (const void *)((const unsigned char *)view + view->process_offset);
    process_count = view->process_count;
    event_channel = channel;
    return AETHER_OK;
}

void terminal_unbind(const struct aether_terminal_route *view) {
    if (route != view)
        return;
    route = NULL;
    processes = NULL;
    process_count = 0;
    event_channel = 0;
    event_head = 0;
    event_count = 0;
}

int terminal_access_snapshot(uint64_t program, uint32_t *slot,
                             struct terminal_peer *peer) {
    if (route == NULL || program == 0)
        return AETHER_DENIED;
    uint64_t sequence =
        atomic_load_explicit(&route->sequence, memory_order_acquire);
    if ((sequence & 1) != 0)
        return AETHER_BUSY;
    uint32_t index = *slot;
    if (index >= process_count ||
        atomic_load_explicit(&processes[index].program, memory_order_relaxed) !=
            program) {
        for (index = 0; index < process_count; ++index)
            if (atomic_load_explicit(&processes[index].program,
                                     memory_order_relaxed) == program)
                break;
    }
    if (index < process_count) {
        const struct aether_terminal_process *process = &processes[index];
        *peer = (struct terminal_peer){
            .epoch = atomic_load_explicit(&route->epoch, memory_order_relaxed),
            .foreground =
                atomic_load_explicit(&route->foreground, memory_order_relaxed),
            .session =
                atomic_load_explicit(&process->session, memory_order_relaxed),
            .group =
                atomic_load_explicit(&process->group, memory_order_relaxed),
            .access =
                atomic_load_explicit(&process->access, memory_order_relaxed),
            .flags =
                atomic_load_explicit(&process->flags, memory_order_relaxed)};
    }
    atomic_thread_fence(memory_order_acquire);
    if (sequence !=
        atomic_load_explicit(&route->sequence, memory_order_acquire))
        return AETHER_BUSY;
    *slot = index;
    return index < process_count ? AETHER_OK : AETHER_DENIED;
}

static bool enqueue_captured(uint32_t kind,
                             const struct aether_terminal_event *snapshot) {
    struct aether_terminal_event event = *snapshot;
    event.version = AETHER_TERMINAL_EVENT_VERSION;
    event.kind = kind;
    if (event.session == 0 || event.group == 0)
        return true;
    for (size_t index = 0; index < event_count; ++index) {
        const struct aether_terminal_event *pending =
            &events[(event_head + index) % EVENT_CAPACITY];
        if (pending->kind == kind && pending->epoch == event.epoch &&
            pending->session == event.session && pending->group == event.group)
            return true;
    }
    if (event_count == EVENT_CAPACITY)
        return false;
    events[(event_head + event_count++) % EVENT_CAPACITY] = event;
    return true;
}

static bool enqueue_event(uint32_t kind) {
    struct aether_terminal_event snapshot = {0};
    return route_snapshot(&snapshot) && enqueue_captured(kind, &snapshot);
}

bool terminal_access_request(const struct aether_terminal_event *event) {
    if (event_channel == 0 || event_count == EVENT_CAPACITY)
        return false;
    events[(event_head + event_count++) % EVENT_CAPACITY] = *event;
    return true;
}

bool terminal_tostop(void) {
    return (settings.local & AETHER_TERMINAL_TOSTOP) != 0;
}

static void send_events(void) {
    while (event_count != 0 && event_channel != 0) {
        struct aether_message message = {.control_length = sizeof(events[0])};
        memcpy(message.control, &events[event_head], sizeof(events[0]));
        if (aether_channel_send(event_channel, &message) != AETHER_OK)
            break;
        event_head = (event_head + 1) % EVENT_CAPACITY;
        --event_count;
    }
}

void terminal_init(void) {
    settings = (struct aether_terminal){
        .version = AETHER_TERMINAL_VERSION,
        .input = AETHER_TERMINAL_ICRNL,
        .output = AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR,
        .local = AETHER_TERMINAL_ICANON | AETHER_TERMINAL_ECHO |
                 AETHER_TERMINAL_ECHOE | AETHER_TERMINAL_ECHOK |
                 AETHER_TERMINAL_ISIG,
        .characters = {4, 127, 21, 0, 1, 0, 3, 28, 26},
        .rows = 24,
        .columns = 80};
    discarding = false;
    literal = false;
}

bool terminal_canonical(void) {
    return (settings.local & AETHER_TERMINAL_ICANON) != 0;
}

uint8_t terminal_minimum(void) {
    return settings.characters[AETHER_TERMINAL_MIN];
}

uint64_t terminal_timeout(void) {
    return (uint64_t)settings.characters[AETHER_TERMINAL_TIME] *
           UINT64_C(100000000);
}

/* What `terminal_write` does once the bytes are known to be wanted, and what
 * the flow-control characters below are put through: the two that ask the far
 * end of a serial line to pause and resume are the link's own business rather
 * than a program's output, and a program that has thrown its output away has
 * not asked for those to be thrown away with it. */
static size_t write_output(const unsigned char *bytes, size_t length) {
    size_t count = 0;
    while (count < length) {
        unsigned char byte = bytes[count];
        bool newline =
            byte == '\n' && (settings.output &
                             (AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR)) ==
                                (AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR);
        if (OUTPUT_CAPACITY - output_count < (newline ? 2U : 1U))
            break;
        if (newline)
            output[(output_head + output_count++) % OUTPUT_CAPACITY] = '\r';
        output[(output_head + output_count++) % OUTPUT_CAPACITY] = byte;
        if (newline || byte == '\r')
            output_column = 0;
        else if (byte == '\t')
            output_column += 8 - output_column % 8;
        else if (byte == '\b' && output_column != 0)
            --output_column;
        else if (byte >= 32 && byte != 127)
            ++output_column;
        ++count;
    }
    return count;
}

/* Everything written to the terminal, from a program and from the echo alike.
 */
size_t terminal_write(const unsigned char *bytes, size_t length) {
    if (discarding)
        return length;
    return write_output(bytes, length);
}

static void append(uint16_t byte) {
    input[(input_head + input_count++) % INPUT_CAPACITY] = byte;
}

static void update_flow(void) {
    if ((settings.input & AETHER_TERMINAL_IXON) == 0)
        output_held = false;
    bool crowded = input_count >= INPUT_CAPACITY - INPUT_CAPACITY / 8 ||
                   (input_crowded && input_count > INPUT_CAPACITY / 2);
    if ((settings.input & AETHER_TERMINAL_IXOFF) == 0)
        crowded = false;
    if (crowded == input_crowded)
        return;
    input_crowded = crowded;
    unsigned char control =
        (unsigned char)(crowded ? AETHER_TERMINAL_STOP : AETHER_TERMINAL_START);
    (void)write_output(&control, 1);
}

static void flush_input(struct serial_device *serial) {
    input_count = 0;
    edit_count = 0;
    literal = false;
    for (unsigned int index = 0; index < INPUT_CAPACITY; ++index) {
        unsigned char discarded;
        if (!serial_read(serial, &discarded))
            break;
    }
    update_flow();
}

void terminal_input_route(struct serial_device *serial, uint64_t epoch) {
    if (input_epoch == epoch)
        return;
    input_epoch = epoch;
    discarding = false;
    output_held = false;
    flush_input(serial);
}

static void commit(bool end) {
    for (size_t index = 0; index < edit_count; ++index)
        append((uint16_t)(editing[index] |
                          (end && index + 1 == edit_count ? INPUT_END : 0U)));
    edit_count = 0;
}

static bool special(unsigned char byte, unsigned int index) {
    return settings.characters[index] != 0 &&
           byte == settings.characters[index];
}

/* Put a byte into the line being edited, or -- when the terminal is not
 * assembling a line -- straight into the ring the reader is given. */
static void store_byte(unsigned char byte, bool echo, bool quoted) {
    if (!terminal_canonical()) {
        append((uint16_t)(byte | (byte == '\n' ? INPUT_END : 0U)));
        if (echo)
            (void)terminal_write(&byte, 1);
        return;
    }
    bool end = !quoted && (byte == '\n' || special(byte, AETHER_TERMINAL_EOL));
    if (edit_count == INPUT_CAPACITY - 1 && !end)
        return;
    edit_width[edit_count] = !echo ? 0
                             : byte == '\t'
                                 ? (unsigned char)(8 - output_column % 8)
                             : byte >= 32 && byte != 127 ? 1
                                                         : 0;
    editing[edit_count++] = byte;
    if (end)
        commit(true);
    if (echo ||
        (byte == '\n' && (settings.local & AETHER_TERMINAL_ECHONL) != 0))
        (void)terminal_write(&byte, 1);
}

/* Take back the spaces that separate the line from the word before it, and then
 * the word: what `^W` is for, and the reason it is worth a character of its own
 * beside `^U` -- a line with a word half typed at the end of it wants the word
 * gone and the rest of the line kept. */
static void erase_word(bool echo) {
    size_t at = edit_count;
    while (at != 0 && (editing[at - 1] == ' ' || editing[at - 1] == '\t'))
        --at;
    while (at != 0 && editing[at - 1] != ' ' && editing[at - 1] != '\t')
        --at;
    if (echo && (settings.local & AETHER_TERMINAL_ECHOE) != 0)
        for (size_t index = edit_count; index > at; --index)
            for (unsigned int width = 0; width < edit_width[index - 1]; ++width)
                (void)terminal_write((const unsigned char *)"\b \b", 3);
    edit_count = at;
}

static void receive_byte(unsigned char byte,
                         const struct aether_terminal_event *snapshot) {
    bool echo = (settings.local & AETHER_TERMINAL_ECHO) != 0;
    /* `^V` asked for the next character to be taken as it is, and this is it.
     */
    if (literal) {
        literal = false;
        store_byte(byte, echo, true);
        return;
    }
    if ((settings.input & AETHER_TERMINAL_IXON) != 0) {
        if (byte == AETHER_TERMINAL_STOP) {
            output_held = true;
            return;
        }
        if (byte == AETHER_TERMINAL_START) {
            output_held = false;
            return;
        }
    }
    if ((settings.input & AETHER_TERMINAL_ISTRIP) != 0)
        byte &= 0x7f;
    if (byte == '\r') {
        if ((settings.input & AETHER_TERMINAL_IGNCR) != 0)
            return;
        if ((settings.input & AETHER_TERMINAL_ICRNL) != 0)
            byte = '\n';
    } else if (byte == '\n' && (settings.input & AETHER_TERMINAL_INLCR) != 0) {
        byte = '\r';
    }
    if ((settings.local & AETHER_TERMINAL_ISIG) != 0) {
        uint32_t kind =
            special(byte, AETHER_TERMINAL_INTR)   ? AETHER_TERMINAL_INTERRUPT
            : special(byte, AETHER_TERMINAL_QUIT) ? AETHER_TERMINAL_QUIT_EVENT
            : special(byte, AETHER_TERMINAL_SUSP) ? AETHER_TERMINAL_SUSPEND
                                                  : 0;
        if (kind != 0) {
            (void)enqueue_captured(kind, snapshot);
            if ((settings.local & AETHER_TERMINAL_NOFLSH) == 0) {
                input_count = 0;
                edit_count = 0;
                output_count = 0;
            }
            if (echo)
                (void)terminal_write((const unsigned char *)"\n", 1);
            return;
        }
    }
    /* The three characters the extended set adds, and they are here rather than
     * below because two of them are not about a line: `^O` decides whether what
     * the program writes is kept at all, and `^V` decides what happens to the
     * character after it, so both mean the same thing whether or not a line is
     * being assembled. */
    if ((settings.local & AETHER_TERMINAL_IEXTEN) != 0) {
        if (special(byte, AETHER_TERMINAL_DISCARD)) {
            discarding = !discarding;
            return;
        }
        if (special(byte, AETHER_TERMINAL_LNEXT)) {
            /* Nothing is echoed for the `^V` itself: what the person who typed
             * it is owed the sight of is the character it is about, and that
             * one is echoed when it arrives. */
            literal = true;
            return;
        }
        if (terminal_canonical() && special(byte, AETHER_TERMINAL_WERASE)) {
            erase_word(echo);
            return;
        }
    }
    if (!terminal_canonical()) {
        store_byte(byte, echo, false);
        return;
    }
    if (special(byte, AETHER_TERMINAL_ERASE)) {
        if (edit_count != 0) {
            --edit_count;
            if (echo) {
                if ((settings.local & AETHER_TERMINAL_ECHOE) != 0) {
                    for (unsigned int width = 0; width < edit_width[edit_count];
                         ++width)
                        (void)terminal_write((const unsigned char *)"\b \b", 3);
                } else
                    (void)terminal_write(&byte, 1);
            }
        }
        return;
    }
    if (special(byte, AETHER_TERMINAL_KILL)) {
        bool erase = echo && (settings.local & AETHER_TERMINAL_ECHOKE) != 0;
        if (erase)
            for (size_t index = edit_count; index != 0; --index)
                for (unsigned int width = 0; width < edit_width[index - 1];
                     ++width)
                    (void)terminal_write((const unsigned char *)"\b \b", 3);
        edit_count = 0;
        if (echo && !erase) {
            if ((settings.local & AETHER_TERMINAL_ECHOK) != 0)
                (void)terminal_write((const unsigned char *)"\n", 1);
            else
                (void)terminal_write(&byte, 1);
        }
        return;
    }
    if (special(byte, AETHER_TERMINAL_EOF)) {
        if (edit_count == 0)
            append(INPUT_EOF | INPUT_END);
        else
            commit(true);
        return;
    }
    store_byte(byte, echo, false);
}

size_t terminal_read(unsigned char *bytes, size_t length, bool *complete) {
    *complete = false;
    bool canonical = terminal_canonical();
    if (canonical) {
        bool line = false;
        for (size_t index = 0; index < input_count; ++index)
            if ((input[(input_head + index) % INPUT_CAPACITY] & INPUT_END) !=
                0) {
                line = true;
                break;
            }
        if (!line)
            return 0;
    }
    size_t count = 0;
    while (count < length && input_count != 0) {
        uint16_t byte = input[input_head];
        input_head = (input_head + 1) % INPUT_CAPACITY;
        --input_count;
        if ((byte & INPUT_EOF) == 0)
            bytes[count++] = (unsigned char)byte;
        if (canonical && (byte & INPUT_END) != 0) {
            *complete = true;
            break;
        }
    }
    update_flow();
    return count;
}

void terminal_poll(struct serial_device *serial) {
    send_events();
    char captured[256];
    size_t captured_count = 0;
    for (unsigned int budget = 0;
         budget < 256 && output_count != 0 && !output_held; ++budget) {
        if (!serial_write(serial, output[output_head]))
            break;
        captured[captured_count++] = (char)output[output_head];
        output_head = (output_head + 1) % OUTPUT_CAPACITY;
        --output_count;
    }
    if (captured_count != 0)
        (void)aether_log_record(captured, captured_count);
    for (unsigned int budget = 0; budget < 256; ++budget) {
        struct aether_terminal_event snapshot = {0};
        if (!route_snapshot(&snapshot))
            break;
        terminal_input_route(serial, snapshot.epoch);
        if (INPUT_CAPACITY - input_count < edit_count + 1 ||
            OUTPUT_CAPACITY - output_count < 32 ||
            event_count == EVENT_CAPACITY)
            break;
        unsigned char byte;
        if (!serial_read(serial, &byte))
            break;
        receive_byte(byte, &snapshot);
    }
    update_flow();
}

int terminal_control(struct aether_terminal *request,
                     struct serial_device *serial) {
    if (request->version != AETHER_TERMINAL_VERSION)
        return AETHER_NOT_SUPPORTED;
    for (size_t index = 0; index < 7; ++index)
        if (request->reserved[index] != 0)
            return AETHER_INVALID;
    uint32_t action = request->action;
    if (action == AETHER_TERMINAL_GET || action == AETHER_TERMINAL_GET_WINDOW) {
        *request = settings;
        request->action = action;
        return AETHER_OK;
    }
    if (action >= AETHER_TERMINAL_SET_NOW &&
        action <= AETHER_TERMINAL_SET_FLUSH) {
        if ((request->input &
             ~(AETHER_TERMINAL_IGNCR | AETHER_TERMINAL_ICRNL |
               AETHER_TERMINAL_INLCR | AETHER_TERMINAL_ISTRIP |
               AETHER_TERMINAL_IXON | AETHER_TERMINAL_IXOFF)) != 0 ||
            (request->output &
             ~(AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR)) != 0 ||
            (request->local &
             ~(AETHER_TERMINAL_ICANON | AETHER_TERMINAL_ECHO |
               AETHER_TERMINAL_ECHOE | AETHER_TERMINAL_ECHOK |
               AETHER_TERMINAL_ECHONL | AETHER_TERMINAL_ISIG |
               AETHER_TERMINAL_NOFLSH | AETHER_TERMINAL_TOSTOP |
               AETHER_TERMINAL_ECHOKE | AETHER_TERMINAL_IEXTEN)) != 0)
            return AETHER_NOT_SUPPORTED;
    }
    if (action == AETHER_TERMINAL_SET_DRAIN ||
        action == AETHER_TERMINAL_SET_FLUSH || action == AETHER_TERMINAL_DRAIN)
        if (output_count != 0 || !serial_idle(serial))
            return AETHER_BUSY;
    if (action == AETHER_TERMINAL_SET_FLUSH ||
        action == AETHER_TERMINAL_FLUSH_INPUT ||
        action == AETHER_TERMINAL_FLUSH_BOTH)
        flush_input(serial);
    if (action == AETHER_TERMINAL_FLUSH_OUTPUT ||
        action == AETHER_TERMINAL_FLUSH_BOTH)
        output_count = 0;
    if (action >= AETHER_TERMINAL_SET_NOW &&
        action <= AETHER_TERMINAL_SET_FLUSH) {
        if (terminal_canonical() &&
            (request->local & AETHER_TERMINAL_ICANON) == 0)
            commit(false);
        if (!terminal_canonical() &&
            (request->local & AETHER_TERMINAL_ICANON) != 0 && input_count != 0)
            input[(input_head + input_count - 1) % INPUT_CAPACITY] |= INPUT_END;
        settings.input = request->input;
        settings.output = request->output;
        settings.local = request->local;
        memcpy(settings.characters, request->characters,
               sizeof(settings.characters));
        update_flow();
    } else if (action == AETHER_TERMINAL_SET_WINDOW) {
        if ((request->rows != settings.rows ||
             request->columns != settings.columns) &&
            !enqueue_event(AETHER_TERMINAL_WINDOW))
            return AETHER_BUSY;
        settings.rows = request->rows;
        settings.columns = request->columns;
    } else if (action < AETHER_TERMINAL_DRAIN ||
               action > AETHER_TERMINAL_FLUSH_BOTH) {
        return AETHER_NOT_SUPPORTED;
    }
    return AETHER_OK;
}
