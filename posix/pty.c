#include "pty.h"
#include "credential.h"
#include "group.h"
#include "nodes.h"
#include "signal.h"

#include <aether/posix.h>
#include <aether/string.h>

#define LINUX_FIONREAD 0x541bU

/* The signals the discipline raises, by the numbers the C library's header
 * gives them. */
enum {
    PTY_SIGHUP = 1,
    PTY_SIGINT = 2,
    PTY_SIGQUIT = 3,
    PTY_SIGCONT = 18,
    PTY_SIGTSTP = 20,
    PTY_SIGWINCH = 28
};

/* The pairs, keyed by the number a program knows them by. */
struct session_pool posix_pty_pool;

/* Whether an end that has nothing to give has left a reader waiting on it. */
static _Atomic bool reader_waiting;

/* And the same for a writer: a program that printed more than the ring has room
 * for has nowhere to put the rest until the master reads what is there. */
static _Atomic bool writer_waiting;

/* How many times something has happened that a reader could have been waiting
 * for. */
static _Atomic uint64_t reader_generation;

/* Something either end of the pair could have been waiting for has happened: a
 * byte arrived for one of them, or a byte left the ring for the other. */
static void pair_wake(void) {
    atomic_fetch_add_explicit(&reader_generation, 1, memory_order_release);
    atomic_store_explicit(&reader_waiting, false, memory_order_relaxed);
    atomic_store_explicit(&writer_waiting, false, memory_order_relaxed);
}

uint64_t posix_pty_generation(void) {
    return atomic_load_explicit(&reader_generation, memory_order_acquire);
}

void posix_pty_init(void) {
    session_pool_init(&posix_pty_pool, sizeof(struct posix_pty),
                      AETHER_POSIX_PTY_LIMIT);
    atomic_store_explicit(&reader_waiting, false, memory_order_relaxed);
    atomic_store_explicit(&reader_generation, 0, memory_order_relaxed);
}

bool posix_pty_owns(uint64_t device) {
    uint32_t major = AETHER_DEVICE_MAJOR(device);
    if (major == AETHER_MAJOR_PTMX)
        return true;
    return major == AETHER_MAJOR_PTS &&
           AETHER_DEVICE_MINOR(device) < AETHER_POSIX_PTY_LIMIT;
}

uint32_t posix_pty_side_of(uint64_t device) {
    return AETHER_DEVICE_MAJOR(device) == AETHER_MAJOR_PTMX ? POSIX_PTY_MASTER
                                                            : POSIX_PTY_SLAVE;
}

/* The pair a node names, if there is one, held: the caller puts it when it is
 * done, because what it has is the pair and not a promise that it is still
 * there. */
struct posix_pty *posix_pty_find(uint64_t device) {
    if (!posix_pty_owns(device) ||
        posix_pty_side_of(device) == POSIX_PTY_MASTER)
        return NULL;
    struct posix_pty *pty =
        session_pool_find(&posix_pty_pool, AETHER_DEVICE_MINOR(device));
    if (pty == NULL || !pty->made) {
        session_pool_put(&posix_pty_pool, pty);
        return NULL;
    }
    return pty;
}

static bool side_of(const struct posix_description *description,
                    uint32_t *side) {
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return false;
    *side = posix_pty_side_of(description->entry.device);
    return true;
}

/* The name a pair's slave is published under, `/dev/pts/<n>` without the `/dev`
 * -- which is the part the devtmpfs is given, because a node is published into
 * the filesystem rather than into a path in it. */
static void node_name(uint32_t number, char name[AETHER_POSIX_NAME_MAX]) {
    size_t used = 0;
    const char *prefix = "pts/";
    for (const char *cursor = prefix; *cursor != '\0'; ++cursor)
        name[used++] = *cursor;
    char digits[16];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + number % 10U);
        number /= 10U;
    } while (number != 0);
    while (count != 0)
        name[used++] = digits[--count];
    name[used] = '\0';
}

/* The number of ends a side has, and the pair the other side is on. */
static uint32_t *opens_of(struct posix_pty *pty, uint32_t side) {
    return side == POSIX_PTY_MASTER ? &pty->master_opens : &pty->slave_opens;
}

/* Take one of a side's ends and let one go, both under the pool's lock. */
static void take_open(struct posix_pty *pty, uint32_t side) {
    ulock_lock(&posix_pty_pool.lock);
    ++*opens_of(pty, side);
    ulock_unlock(&posix_pty_pool.lock);
}

/* Let one go, and with the last of them the pair itself: what is left to do
 * when the counting says so is the pair's own disposal, and it is done outside
 * the lock because reaching the node publisher and the signal server is
 * reaching other pools. */
static bool drop_open(struct posix_pty *pty, uint32_t side) {
    ulock_lock(&posix_pty_pool.lock);
    uint32_t *opens = opens_of(pty, side);
    if (*opens != 0)
        --*opens;
    bool gone = pty->master_opens == 0 && pty->slave_opens == 0;
    bool last = *opens == 0;
    if (gone)
        pty->made = false;
    ulock_unlock(&posix_pty_pool.lock);
    /* An end whose peer is gone has to wake whoever was waiting on it: a reader
     * parked on an end that will never be written to again would otherwise wait
     * for something that cannot happen. */
    pair_wake();
    if (gone) {
        /* The last end has gone, so the pair has. */
        char name[AETHER_POSIX_NAME_MAX];
        node_name((uint32_t)pty->link.id, name);
        posix_nodes_devtmpfs_unpublish(name);
        session_pool_release(&posix_pty_pool, pty);
    }
    return last;
}

/* Whether an end may still be written to and read from, which is the question
 * the two directions answer differently: a reader of an end whose peer has gone
 * reads an end of file, and a writer of one is writing into nothing. */
static bool peer_open(const struct posix_pty *pty, uint32_t side) {
    return side == POSIX_PTY_MASTER ? pty->slave_opens != 0
                                    : pty->master_opens != 0;
}

/* Put the pair back to what a program that has just opened the multiplexer
 * should find: the settings a terminal comes up with, nothing typed at it, and
 * nothing written by it. */
static void reset(struct posix_pty *pty) {
    pty->locked = true;
    pty->session = 0;
    pty->foreground = 0;
    pty->epoch = 0;
    pty->settings = (struct aether_terminal){
        .version = AETHER_TERMINAL_VERSION,
        .input = AETHER_TERMINAL_ICRNL,
        .output = AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR,
        .local = AETHER_TERMINAL_ICANON | AETHER_TERMINAL_ECHO |
                 AETHER_TERMINAL_ECHOE | AETHER_TERMINAL_ECHOK |
                 AETHER_TERMINAL_ISIG,
        .characters = {4, 127, 21, 0, 1, 0, 3, 28, 26},
        .rows = 24,
        .columns = 80};
    pty->discarding = false;
    pty->literal = false;
    pty->input_head = 0;
    pty->input_count = 0;
    pty->edit_count = 0;
    pty->output_head = 0;
    pty->output_count = 0;
    pty->output_column = 0;
    pty->output_held = false;
}

/* Add a byte to the ring the slave reads, with either sentinel above it. */
static bool append_input(struct posix_pty *pty, uint16_t byte) {
    if (pty->input_count == POSIX_PTY_INPUT_CAPACITY)
        return false;
    pty->input[(pty->input_head + pty->input_count) %
               POSIX_PTY_INPUT_CAPACITY] = byte;
    ++pty->input_count;
    /* A byte for the slave is a byte a reader of it may have been waiting
     * for; see `pair_wake`. */
    pair_wake();
    return true;
}

/* Add a byte to the ring the master reads. */
static size_t write_output(struct posix_pty *pty, const unsigned char *bytes,
                           size_t length) {
    /* `^O` throws away what the program writes until it is typed again -- what
     * a person does to stop a program that is printing faster than they can
     * read it. */
    if (pty->discarding)
        return length;
    bool onlcr = (pty->settings.output &
                  (AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR)) ==
                 (AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR);
    size_t count = 0;
    while (count < length) {
        unsigned char byte = bytes[count];
        bool newline = byte == '\n' && onlcr;
        if (POSIX_PTY_OUTPUT_CAPACITY - pty->output_count < (newline ? 2U : 1U))
            break;
        if (newline)
            pty->output[(pty->output_head + pty->output_count++) %
                        POSIX_PTY_OUTPUT_CAPACITY] = '\r';
        pty->output[(pty->output_head + pty->output_count++) %
                    POSIX_PTY_OUTPUT_CAPACITY] = byte;
        if (newline || byte == '\r')
            pty->output_column = 0;
        else if (byte == '\t')
            pty->output_column += 8 - pty->output_column % 8;
        else if (byte == '\b' && pty->output_column != 0)
            --pty->output_column;
        else if (byte >= 32 && byte != 127)
            ++pty->output_column;
        ++count;
    }
    if (count != 0)
        pair_wake();
    return count;
}

/* The output discipline, from inside the file where the echo is written. */
static size_t echo(struct posix_pty *pty, const unsigned char *bytes,
                   size_t length) {
    return write_output(pty, bytes, length);
}

static bool canonical(const struct posix_pty *pty) {
    return (pty->settings.local & AETHER_TERMINAL_ICANON) != 0;
}

static bool special(const struct posix_pty *pty, unsigned char byte,
                    unsigned int index) {
    return pty->settings.characters[index] != 0 &&
           byte == pty->settings.characters[index];
}

/* Move the line being edited into the ring, with the end-of-line sentinel on
 * its last byte when there is one. */
static void commit(struct posix_pty *pty, bool end) {
    for (size_t index = 0; index < pty->edit_count; ++index)
        (void)append_input(pty, (uint16_t)(pty->editing[index] |
                                           (end && index + 1 == pty->edit_count
                                                ? POSIX_PTY_INPUT_END
                                                : 0U)));
    pty->edit_count = 0;
}

/* Raise a signal on the terminal's foreground group, if it has one. */
static void raise_signal(struct posix_pty *pty, unsigned int number) {
    if (pty->foreground != 0)
        posix_signal_group(pty->foreground, number);
}

/* A byte typed at the master, on its way to the slave: the whole of the input
 * discipline, and the reason a pty is not a pipe. */
/* Put a byte into the line being edited, or -- when the terminal is not
 * assembling a line -- straight into the ring the slave reads. */
static void store_byte(struct posix_pty *pty, unsigned char byte, bool echoing,
                       bool quoted) {
    if (!canonical(pty)) {
        (void)append_input(
            pty, (uint16_t)(byte | (byte == '\n' ? POSIX_PTY_INPUT_END : 0U)));
        if (echoing)
            (void)echo(pty, &byte, 1);
        return;
    }
    bool end =
        !quoted && (byte == '\n' || special(pty, byte, AETHER_TERMINAL_EOL));
    if (pty->edit_count == POSIX_PTY_INPUT_CAPACITY - 1 && !end)
        return;
    pty->edit_width[pty->edit_count] =
        !echoing       ? 0
        : byte == '\t' ? (unsigned char)(8 - pty->output_column % 8)
        : byte >= 32 && byte != 127 ? 1
                                    : 0;
    pty->editing[pty->edit_count++] = byte;
    if (end)
        commit(pty, true);
    if (echoing ||
        (byte == '\n' && (pty->settings.local & AETHER_TERMINAL_ECHONL) != 0))
        (void)echo(pty, &byte, 1);
}

/* Take back the spaces that separate the line from the word before it, and then
 * the word: what `^W` is for, and the reason it is worth a character of its own
 * beside `^U` -- a line with a word half typed at the end of it wants the word
 * gone and the rest of the line kept. */
static void erase_word(struct posix_pty *pty, bool echoing) {
    size_t at = pty->edit_count;
    while (at != 0 &&
           (pty->editing[at - 1] == ' ' || pty->editing[at - 1] == '\t'))
        --at;
    while (at != 0 && pty->editing[at - 1] != ' ' &&
           pty->editing[at - 1] != '\t')
        --at;
    if (echoing && (pty->settings.local & AETHER_TERMINAL_ECHOE) != 0)
        for (size_t index = pty->edit_count; index > at; --index)
            for (unsigned int width = 0; width < pty->edit_width[index - 1];
                 ++width)
                (void)echo(pty, (const unsigned char *)"\b \b", 3);
    pty->edit_count = at;
}

static void receive_byte(struct posix_pty *pty, unsigned char byte) {
    bool echoing = (pty->settings.local & AETHER_TERMINAL_ECHO) != 0;
    /* `^V` asked for the next character to be taken as it is, and this is it.
     */
    if (pty->literal) {
        pty->literal = false;
        store_byte(pty, byte, echoing, true);
        return;
    }
    if ((pty->settings.input & AETHER_TERMINAL_IXON) != 0) {
        if (byte == AETHER_TERMINAL_STOP) {
            pty->output_held = true;
            return;
        }
        if (byte == AETHER_TERMINAL_START) {
            pty->output_held = false;
            return;
        }
    }
    if ((pty->settings.input & AETHER_TERMINAL_ISTRIP) != 0)
        byte &= 0x7f;
    if (byte == '\r') {
        if ((pty->settings.input & AETHER_TERMINAL_IGNCR) != 0)
            return;
        if ((pty->settings.input & AETHER_TERMINAL_ICRNL) != 0)
            byte = '\n';
    } else if (byte == '\n' &&
               (pty->settings.input & AETHER_TERMINAL_INLCR) != 0) {
        byte = '\r';
    }
    if ((pty->settings.local & AETHER_TERMINAL_ISIG) != 0) {
        unsigned int number = 0;
        if (special(pty, byte, AETHER_TERMINAL_INTR))
            number = PTY_SIGINT;
        else if (special(pty, byte, AETHER_TERMINAL_QUIT))
            number = PTY_SIGQUIT;
        else if (special(pty, byte, AETHER_TERMINAL_SUSP))
            number = PTY_SIGTSTP;
        if (number != 0) {
            if ((pty->settings.local & AETHER_TERMINAL_NOFLSH) == 0) {
                pty->input_count = 0;
                pty->edit_count = 0;
                pty->output_count = 0;
            }
            if (echoing)
                (void)echo(pty, (const unsigned char *)"\n", 1);
            raise_signal(pty, number);
            return;
        }
    }
    /* The three characters the extended set adds, and they are here rather than
     * below because two of them are not about a line: `^O` decides whether what
     * the program writes is kept at all, and `^V` decides what happens to the
     * character after it, so both mean the same thing whether or not a line is
     * being assembled. */
    if ((pty->settings.local & AETHER_TERMINAL_IEXTEN) != 0) {
        if (special(pty, byte, AETHER_TERMINAL_DISCARD)) {
            pty->discarding = !pty->discarding;
            return;
        }
        if (special(pty, byte, AETHER_TERMINAL_LNEXT)) {
            /* Nothing is echoed for the `^V` itself: what the person who typed
             * it is owed the sight of is the character it is about, and that
             * one is echoed when it arrives. */
            pty->literal = true;
            return;
        }
        if (canonical(pty) && special(pty, byte, AETHER_TERMINAL_WERASE)) {
            erase_word(pty, echoing);
            return;
        }
    }
    if (!canonical(pty)) {
        store_byte(pty, byte, echoing, false);
        return;
    }
    if (special(pty, byte, AETHER_TERMINAL_ERASE)) {
        if (pty->edit_count != 0) {
            --pty->edit_count;
            if (echoing) {
                if ((pty->settings.local & AETHER_TERMINAL_ECHOE) != 0) {
                    for (unsigned int width = 0;
                         width < pty->edit_width[pty->edit_count]; ++width)
                        (void)echo(pty, (const unsigned char *)"\b \b", 3);
                } else {
                    (void)echo(pty, &byte, 1);
                }
            }
        }
        return;
    }
    if (special(pty, byte, AETHER_TERMINAL_KILL)) {
        bool erase =
            echoing && (pty->settings.local & AETHER_TERMINAL_ECHOKE) != 0;
        if (erase) {
            for (size_t index = pty->edit_count; index != 0; --index)
                for (unsigned int width = 0; width < pty->edit_width[index - 1];
                     ++width)
                    (void)echo(pty, (const unsigned char *)"\b \b", 3);
        }
        pty->edit_count = 0;
        if (echoing && !erase) {
            if ((pty->settings.local & AETHER_TERMINAL_ECHOK) != 0)
                (void)echo(pty, (const unsigned char *)"\n", 1);
            else
                (void)echo(pty, &byte, 1);
        }
        return;
    }
    if (special(pty, byte, AETHER_TERMINAL_EOF)) {
        /* `^D` at the start of a line is the reader being told there is nothing
         * more to read; anywhere else it hands over what has been typed so far,
         * which is what makes it a way of finishing a line without a newline.
         */
        if (pty->edit_count == 0)
            (void)append_input(pty, POSIX_PTY_INPUT_EOF | POSIX_PTY_INPUT_END);
        else
            commit(pty, true);
        return;
    }
    store_byte(pty, byte, echoing, false);
}

/* Whether the slave has a whole line to be given, which is the question a
 * canonical read asks before it will return anything: a reader told half a line
 * would have to be told which half, and Unix chose to tell it nothing until the
 * line is there. */
static bool line_waiting(const struct posix_pty *pty) {
    for (size_t index = 0; index < pty->input_count; ++index)
        if ((pty->input[(pty->input_head + index) % POSIX_PTY_INPUT_CAPACITY] &
             POSIX_PTY_INPUT_END) != 0)
            return true;
    return false;
}

/* Take bytes out of the ring the slave reads. */
static size_t take_input(struct posix_pty *pty,
                         const struct posix_description *description,
                         uint8_t *bytes, size_t length, bool *complete) {
    *complete = false;
    bool edit = canonical(pty);
    if (edit && !line_waiting(pty))
        return 0;
    size_t count = 0;
    while (count < length && pty->input_count != 0) {
        uint16_t byte = pty->input[pty->input_head];
        pty->input_head = (pty->input_head + 1) % POSIX_PTY_INPUT_CAPACITY;
        --pty->input_count;
        if ((byte & POSIX_PTY_INPUT_EOF) == 0)
            bytes[count++] = (unsigned char)byte;
        if (edit && (byte & POSIX_PTY_INPUT_END) != 0) {
            *complete = true;
            break;
        }
    }
    (void)description;
    return count;
}

/* Take bytes out of the ring the master reads. */
static size_t take_output(struct posix_pty *pty, uint8_t *bytes,
                          size_t length) {
    size_t count = 0;
    while (count < length && pty->output_count != 0) {
        bytes[count++] = pty->output[pty->output_head];
        pty->output_head = (pty->output_head + 1) % POSIX_PTY_OUTPUT_CAPACITY;
        --pty->output_count;
    }
    if (count != 0)
        pair_wake();
    return count;
}

int posix_pty_open_master(struct posix_process *process, uint32_t status,
                          uint32_t flags, uint32_t *number) {
    size_t id = 0;
    struct posix_pty *pty = session_pool_acquire(&posix_pty_pool, &id);
    if (pty == NULL)
        return AETHER_LIMIT;
    reset(pty);
    pty->made = true;
    pty->master_opens = 1;
    pty->slave_opens = 0;
    /* The slave's node is published here and not at boot, because the number it
     * is named by is the number this pair was just given. */
    char name[AETHER_POSIX_NAME_MAX];
    /* `/dev/pts/<n>`: the directory is made by the node publisher as it walks
     * the name, so a machine whose image has no `/dev/pts` grows one the moment
     * the first pair is made. */
    node_name((uint32_t)id, name);
    struct posix_device device = {
        .mode = 0020620, .device = AETHER_DEVICE_PTS(id), .subsystem = "tty"};
    memcpy(device.name, name, strlen(name) + 1);
    int result = posix_nodes_devtmpfs_publish(&device);
    if (result != AETHER_OK) {
        session_pool_release(&posix_pty_pool, pty);
        return result;
    }
    /* The master's descriptor carries the pair's own number in its minor, and
     * not the bare multiplexer device: it is what the two questions about "the
     * master I am holding" are answered from -- which pair it is, and what its
     * slave is called. */
    struct aether_archive_entry entry = {
        .mode = 0020620,
        .device = AETHER_DEVICE(AETHER_MAJOR_PTMX, (uint32_t)id)};
    result = posix_install_device(process, &entry, status, flags);
    if (result < 0) {
        /* The pair did not become a descriptor, so it never became anything:
         * the node published above goes back with it, or the next pair to be
         * given this number would find its own name already taken. */
        posix_nodes_devtmpfs_unpublish(name);
        session_pool_release(&posix_pty_pool, pty);
        return result;
    }
    process->descriptors[result].description->pty = pty;
    process->descriptors[result].description->kind = POSIX_DESCRIPTION_PTY;
    *number = (uint32_t)id;
    return result;
}

int posix_pty_open_slave(struct posix_process *process, uint32_t number,
                         uint32_t status, uint32_t flags) {
    struct posix_pty *pty = session_pool_find(&posix_pty_pool, (size_t)number);
    if (pty == NULL || !pty->made) {
        session_pool_put(&posix_pty_pool, pty);
        return AETHER_POSIX_NO_DEVICE;
    }
    /* A pair that has not been unlocked names a terminal nobody may attach to
     * yet -- see `locked`. */
    if (pty->locked) {
        session_pool_put(&posix_pty_pool, pty);
        return AETHER_POSIX_PERMISSION;
    }
    /* The end is counted before the descriptor that will name it exists, so
     * that the pair cannot be given back between the two: the pair is over when
     * neither side has an end, and this is the end. */
    take_open(pty, POSIX_PTY_SLAVE);
    struct aether_archive_entry entry = {.mode = 0020620,
                                         .device = AETHER_DEVICE_PTS(number)};
    int result = posix_install_device(process, &entry, status, flags);
    if (result < 0) {
        (void)drop_open(pty, POSIX_PTY_SLAVE);
        session_pool_put(&posix_pty_pool, pty);
        return result;
    }
    /* The description keeps the pair by pointer and not by a reference of the
     * pool's, so what keeps it alive from here is the open count above: the
     * pair is released only when neither end is open, and every description
     * that points at it is one of the ends. */
    process->descriptors[result].description->pty = pty;
    process->descriptors[result].description->kind = POSIX_DESCRIPTION_PTY;
    session_pool_put(&posix_pty_pool, pty);
    return result;
}

void posix_pty_close(struct posix_description *description) {
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return;
    struct posix_pty *pty = description->pty;
    description->pty = NULL;
    uint32_t side = posix_pty_side_of(description->entry.device);
    /* This end is not the last of its side, or the pair is already gone -- in
     * which case `drop_open` has given it back and there is nothing here to
     * ask. */
    if (!drop_open(pty, side) || pty->session == 0 || !peer_open(pty, side))
        return;
    /* The session that had this terminal as its controlling one has lost it,
     * and either end can take it away: the last slave closing is a shell
     * exiting, and the last master closing is the terminal emulator doing the
     * same -- which is the case a compositor's own terminal creates, since
     * closing its window closes that descriptor and nothing else. */
    uint32_t foreground = pty->foreground;
    pty->session = 0;
    pty->foreground = 0;
    ++pty->epoch;
    posix_signal_group(foreground, PTY_SIGHUP);
    posix_signal_group(foreground, PTY_SIGCONT);
}

int posix_pty_read(struct posix_description *description, uint8_t *bytes,
                   size_t length, size_t *actual) {
    *actual = 0;
    uint32_t side = 0;
    if (!side_of(description, &side))
        return AETHER_POSIX_NOT_TERMINAL;
    struct posix_pty *pty = description->pty;
    if (side == POSIX_PTY_MASTER) {
        *actual = take_output(pty, bytes, length);
        /* A master whose slave has gone reads an end of file once what was
         * written has been read; a master whose slave is still there but has
         * written nothing waits. */
        if (*actual == 0) {
            if (!peer_open(pty, side))
                return AETHER_OK;
            if ((description->status & AETHER_POSIX_NONBLOCK) != 0)
                return AETHER_POSIX_WOULD_BLOCK;
            atomic_store_explicit(&reader_waiting, true, memory_order_relaxed);
            return AETHER_BUSY;
        }
        return AETHER_OK;
    }
    bool complete = false;
    *actual = take_input(pty, description, bytes, length, &complete);
    if (*actual == 0) {
        if (!peer_open(pty, side))
            return AETHER_OK;
        if ((description->status & AETHER_POSIX_NONBLOCK) != 0)
            return AETHER_POSIX_WOULD_BLOCK;
        atomic_store_explicit(&reader_waiting, true, memory_order_relaxed);
        return AETHER_BUSY;
    }
    return AETHER_OK;
}

int posix_pty_write(struct posix_description *description, const uint8_t *bytes,
                    size_t length, size_t *actual) {
    *actual = 0;
    uint32_t side = 0;
    if (!side_of(description, &side))
        return AETHER_POSIX_NOT_TERMINAL;
    struct posix_pty *pty = description->pty;
    if (!peer_open(pty, side)) {
        /* A write to an end nobody holds is a hangup, and Unix delivers it as a
         * signal as well as an error: a program that writes to a terminal whose
         * emulator has gone is told the same way it is told about a broken
         * pipe. */
        if (side == POSIX_PTY_SLAVE)
            raise_signal(pty, PTY_SIGHUP);
        return AETHER_POSIX_IO_ERROR;
    }
    if (side == POSIX_PTY_MASTER) {
        /* What a person typed: through the discipline, one byte at a time,
         * because a special character is a byte the discipline must see on its
         * own. */
        for (size_t index = 0; index < length; ++index)
            receive_byte(pty, bytes[index]);
        *actual = length;
        return AETHER_OK;
    }
    /* What the program printed. */
    *actual = write_output(pty, bytes, length);
    if (*actual == 0) {
        if ((description->status & AETHER_POSIX_NONBLOCK) != 0)
            return AETHER_POSIX_WOULD_BLOCK;
        atomic_store_explicit(&writer_waiting, true, memory_order_relaxed);
        return AETHER_BUSY;
    }
    return AETHER_OK;
}

bool posix_pty_at_end(const struct posix_description *description) {
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return false;
    uint32_t side = posix_pty_side_of(description->entry.device);
    return !peer_open(description->pty, side);
}

bool posix_pty_ready(struct posix_description *description, uint32_t direction,
                     int *ready, int *hangup) {
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return false;
    struct posix_pty *pty = description->pty;
    uint32_t side = posix_pty_side_of(description->entry.device);
    bool open = peer_open(pty, side);
    /* A write is ready whenever there is somewhere for it to go, which for a
     * terminal is any time the reader is still holding its end. */
    if (direction != 0) {
        *ready = open ? 1 : 0;
        *hangup = open ? 0 : 1;
        return true;
    }
    if (side == POSIX_PTY_MASTER)
        *ready = pty->output_count != 0 || !open;
    else
        *ready = (canonical(pty) ? line_waiting(pty) : pty->input_count != 0) ||
                 !open;
    *hangup = open ? 0 : 1;
    return true;
}

bool posix_pty_pending(void) {
    return atomic_load_explicit(&reader_waiting, memory_order_relaxed) ||
           atomic_load_explicit(&writer_waiting, memory_order_relaxed);
}

int posix_pty_number(struct posix_description *description, uint32_t *number) {
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return AETHER_POSIX_NOT_TERMINAL;
    *number = AETHER_DEVICE_MINOR(description->entry.device);
    return AETHER_OK;
}

/* Whether the settings a program has asked to adopt are ones this can keep. */
static bool supported(const struct aether_terminal *request) {
    const uint32_t input = AETHER_TERMINAL_IGNCR | AETHER_TERMINAL_ICRNL |
                           AETHER_TERMINAL_INLCR | AETHER_TERMINAL_ISTRIP |
                           AETHER_TERMINAL_IXON | AETHER_TERMINAL_IXOFF;
    const uint32_t output = AETHER_TERMINAL_OPOST | AETHER_TERMINAL_ONLCR;
    const uint32_t local = AETHER_TERMINAL_ICANON | AETHER_TERMINAL_ECHO |
                           AETHER_TERMINAL_ECHOE | AETHER_TERMINAL_ECHOK |
                           AETHER_TERMINAL_ECHONL | AETHER_TERMINAL_ISIG |
                           AETHER_TERMINAL_NOFLSH | AETHER_TERMINAL_TOSTOP |
                           AETHER_TERMINAL_ECHOKE | AETHER_TERMINAL_IEXTEN;
    if ((request->input & ~input) != 0 || (request->output & ~output) != 0 ||
        (request->local & ~local) != 0)
        return false;
    return true;
}

/* Empty the rings a `TCFLSH` asks to have emptied, and the line being edited
 * with them: a flush that left half a line behind would hand the reader a line
 * nobody finished typing. */
static void flush(struct posix_pty *pty, uint32_t what) {
    if (what & 1U) {
        pty->input_head = 0;
        pty->input_count = 0;
        pty->edit_count = 0;
    }
    if (what & 2U) {
        pty->output_head = 0;
        pty->output_count = 0;
        pty->output_column = 0;
        pty->output_held = false;
    }
}

int posix_pty_terminal(struct posix_description *description,
                       struct aether_terminal *request) {
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return AETHER_POSIX_NOT_TERMINAL;
    struct posix_pty *pty = description->pty;
    if (request->version != AETHER_TERMINAL_VERSION)
        return AETHER_NOT_SUPPORTED;
    for (unsigned int index = 0; index < 7; ++index)
        if (request->reserved[index] != 0)
            return AETHER_INVALID;
    switch (request->action) {
    case AETHER_TERMINAL_GET:
        request->input = pty->settings.input;
        request->output = pty->settings.output;
        request->local = pty->settings.local;
        memcpy(request->characters, pty->settings.characters,
               sizeof(request->characters));
        return AETHER_OK;
    case AETHER_TERMINAL_GET_WINDOW:
        request->rows = pty->settings.rows;
        request->columns = pty->settings.columns;
        return AETHER_OK;
    case AETHER_TERMINAL_SET_WINDOW: {
        bool changed = request->rows != pty->settings.rows ||
                       request->columns != pty->settings.columns;
        pty->settings.rows = request->rows;
        pty->settings.columns = request->columns;
        /* A program that has been told the window is a different size redraws
         * itself, which is what makes a terminal that does not send this
         * impossible to resize. */
        if (changed)
            raise_signal(pty, PTY_SIGWINCH);
        return AETHER_OK;
    }
    case AETHER_TERMINAL_FLUSH_INPUT:
        flush(pty, 1);
        return AETHER_OK;
    case AETHER_TERMINAL_FLUSH_OUTPUT:
        flush(pty, 2);
        return AETHER_OK;
    case AETHER_TERMINAL_FLUSH_BOTH:
        flush(pty, 3);
        return AETHER_OK;
    case AETHER_TERMINAL_DRAIN:
        /* Nothing to wait for, and this is not a shortcut: a pty has no wire.
         */
        return AETHER_OK;
    case AETHER_TERMINAL_SET_NOW:
    case AETHER_TERMINAL_SET_DRAIN:
    case AETHER_TERMINAL_SET_FLUSH:
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    if (!supported(request)) {
        return AETHER_NOT_SUPPORTED;
    }
    bool was = canonical(pty);
    bool now = (request->local & AETHER_TERMINAL_ICANON) != 0;
    /* Leaving canonical mode hands over the line that was being edited, and
     * entering it makes the bytes already waiting a line of their own. */
    if (was && !now)
        commit(pty, false);
    pty->settings.input = request->input;
    pty->settings.output = request->output;
    pty->settings.local = request->local;
    memcpy(pty->settings.characters, request->characters,
           sizeof(pty->settings.characters));
    if (!was && now && pty->input_count != 0) {
        size_t index =
            (pty->input_head + pty->input_count - 1) % POSIX_PTY_INPUT_CAPACITY;
        pty->input[index] |= POSIX_PTY_INPUT_END;
    }
    ++pty->epoch;
    return AETHER_OK;
}

int posix_pty_ioctl(struct posix_description *description, uint64_t request,
                    uint8_t *buffer, size_t length, size_t *actual) {
    *actual = 0;
    if (description->kind != POSIX_DESCRIPTION_PTY)
        return AETHER_POSIX_NOT_TERMINAL;
    struct posix_pty *pty = description->pty;
    if (request == LINUX_FIONREAD) {
        if (buffer == NULL || length != sizeof(int32_t))
            return AETHER_INVALID;
        int32_t available = 0;
        if (posix_pty_side_of(description->entry.device) == POSIX_PTY_MASTER) {
            available = (int32_t)pty->output_count;
        } else {
            /* Canonical reads stop at complete lines. EOF is a delimiter
             * without a byte of its own. */
            int32_t complete = 0;
            for (size_t offset = 0; offset < pty->input_count; ++offset) {
                size_t index =
                    (pty->input_head + offset) % POSIX_PTY_INPUT_CAPACITY;
                uint16_t byte = pty->input[index];
                if ((byte & POSIX_PTY_INPUT_EOF) == 0)
                    ++available;
                if ((byte & POSIX_PTY_INPUT_END) != 0)
                    complete = available;
            }
            if (canonical(pty))
                available = complete;
        }
        memcpy(buffer, &available, sizeof(available));
        *actual = sizeof(available);
        return AETHER_OK;
    }
    if (request == AETHER_POSIX_PTY_TERMINAL) {
        if (buffer == NULL || length != sizeof(struct aether_terminal))
            return AETHER_INVALID;
        int result = posix_pty_terminal(
            description, (struct aether_terminal *)(void *)buffer);
        /* The block is the answer as well as the question: the caller is told
         * how much of it came back, and the whole of it did -- an answer of
         * nothing is what the library reads as a truncated reply, which is what
         * it was calling this until the count was filled in here. */
        if (result == AETHER_OK)
            *actual = sizeof(struct aether_terminal);
        return result;
    }
    if (request == AETHER_POSIX_PTY_NUMBER) {
        /* The number a program needs to build the slave's name. */
        if (buffer == NULL || length < sizeof(uint32_t))
            return AETHER_INVALID;
        uint32_t number = AETHER_DEVICE_MINOR(description->entry.device);
        memcpy(buffer, &number, sizeof(number));
        *actual = sizeof(number);
        return AETHER_OK;
    }
    if (request == AETHER_POSIX_PTY_UNLOCK) {
        int32_t value = 0;
        if (buffer == NULL || length < sizeof(value))
            return AETHER_INVALID;
        memcpy(&value, buffer, sizeof(value));
        pty->locked = value != 0;
        return AETHER_OK;
    }
    return AETHER_NOT_SUPPORTED;
}

/* A session taking a pair as its controlling terminal. */
static int acquire(struct posix_process *process, struct posix_pty *pty,
                   bool force) {
    if (process->sid != process->pid || process->terminal != NULL ||
        (process->pty != NULL && process->pty != pty))
        return AETHER_POSIX_PERMISSION;
    if (pty->session != 0 && pty->session != process->sid) {
        if (!force || !posix_capable(process, AETHER_POSIX_CAP_SYS_ADMIN))
            return AETHER_POSIX_PERMISSION;
        if (pty->epoch == UINT64_MAX)
            return AETHER_LIMIT;
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *member = posix_processes[index];
            if (member != NULL && member->pty == pty)
                member->pty = NULL;
        }
        pty->session = 0;
        pty->foreground = 0;
    }
    if (process->pty == pty)
        return AETHER_OK;
    if (pty->session == 0) {
        ++pty->epoch;
        pty->session = process->sid;
        pty->foreground = process->pgid;
    }
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->pid != 0 && member->sid == process->sid &&
            member->state == AETHER_POSIX_RUNNING)
            member->pty = pty;
    }
    return AETHER_OK;
}

/* A process giving up the pair it had, which the shell does when it exits. */
void posix_pty_exit(struct posix_process *process) {
    struct posix_pty *pty = process->pty;
    process->pty = NULL;
    if (pty == NULL || process->sid != process->pid)
        return;
    uint32_t foreground = pty->foreground;
    pty->session = 0;
    pty->foreground = 0;
    ++pty->epoch;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->pty == pty)
            member->pty = NULL;
    }
    posix_signal_group(foreground, PTY_SIGHUP);
    posix_signal_group(foreground, PTY_SIGCONT);
}

/* `/dev/tty` for a process whose controlling terminal is a pair: the slave of
 * that pair, which is the end such a process is meant to reach. */
int posix_pty_controlling_open(struct posix_process *process, uint32_t status,
                               uint32_t flags) {
    if (process->pty == NULL)
        return AETHER_POSIX_NO_DEVICE;
    struct posix_pty *pty = process->pty;
    struct aether_archive_entry entry = {
        .mode = 0020620, .device = AETHER_DEVICE_PTS((uint32_t)pty->link.id)};
    take_open(pty, POSIX_PTY_SLAVE);
    int result = posix_install_device(process, &entry, status, flags);
    if (result < 0) {
        (void)drop_open(pty, POSIX_PTY_SLAVE);
        return result;
    }
    process->descriptors[result].description->pty = pty;
    process->descriptors[result].description->kind = POSIX_DESCRIPTION_PTY;
    return result;
}

/* The requests a program makes of a terminal, answered for a pair. */
int posix_pty_terminal_request(struct posix_process *process,
                               struct posix_description *description,
                               struct aether_posix_control *control) {
    uint64_t *arguments = control->arguments;
    struct posix_pty *pty = description->pty;
    uint64_t operation = arguments[1];
    if (operation == AETHER_POSIX_TERMINAL_OPEN_PEER) {
        if (posix_pty_side_of(description->entry.device) != POSIX_PTY_MASTER)
            return AETHER_POSIX_NOT_TERMINAL;
        uint32_t status = (uint32_t)arguments[2];
        uint32_t options = (uint32_t)(arguments[2] >> 32);
        if ((status & ~(AETHER_POSIX_READ | AETHER_POSIX_WRITE |
                        AETHER_POSIX_NONBLOCK)) != 0 ||
            (status & (AETHER_POSIX_READ | AETHER_POSIX_WRITE)) == 0 ||
            (options & ~AETHER_POSIX_OPEN_NOCTTY) != 0 ||
            (arguments[3] & ~(uint64_t)AETHER_POSIX_FD_CLOEXEC) != 0)
            return AETHER_INVALID;
        int descriptor = posix_pty_open_slave(process, (uint32_t)pty->link.id,
                                              status, (uint32_t)arguments[3]);
        if (descriptor < 0)
            return descriptor;
        if ((options & AETHER_POSIX_OPEN_NOCTTY) == 0 &&
            process->sid == process->pid && process->terminal == NULL &&
            process->pty == NULL && pty->session == 0)
            (void)acquire(process, pty, false);
        arguments[0] = (uint32_t)descriptor;
        return AETHER_OK;
    }
    if (operation < AETHER_POSIX_TERMINAL_GET_GROUP ||
        operation > AETHER_POSIX_TERMINAL_RELEASE ||
        (operation != AETHER_POSIX_TERMINAL_SET_GROUP && arguments[3] != 0) ||
        (operation != AETHER_POSIX_TERMINAL_SET_GROUP &&
         operation != AETHER_POSIX_TERMINAL_ACQUIRE && arguments[2] != 0))
        return AETHER_INVALID;
    if (operation == AETHER_POSIX_TERMINAL_ACQUIRE)
        return arguments[2] <= 1 ? acquire(process, pty, arguments[2] != 0)
                                 : AETHER_INVALID;
    bool master_query =
        posix_pty_side_of(description->entry.device) == POSIX_PTY_MASTER &&
        (operation == AETHER_POSIX_TERMINAL_GET_GROUP ||
         operation == AETHER_POSIX_TERMINAL_GET_SESSION);
    if (!master_query && (process->pty != pty || pty->session != process->sid))
        return AETHER_POSIX_NOT_TERMINAL;
    if (operation == AETHER_POSIX_TERMINAL_RELEASE) {
        posix_pty_exit(process);
        return AETHER_OK;
    }
    if (operation == AETHER_POSIX_TERMINAL_GET_GROUP) {
        arguments[0] = pty->foreground;
        return AETHER_OK;
    }
    if (operation == AETHER_POSIX_TERMINAL_GET_SESSION) {
        if (pty->session == 0)
            return AETHER_POSIX_NOT_TERMINAL;
        arguments[0] = pty->session;
        return AETHER_OK;
    }
    if (arguments[2] == 0 || arguments[2] > INT32_MAX)
        return AETHER_INVALID;
    if (!posix_group_exists((uint32_t)arguments[2], process->sid))
        return AETHER_POSIX_PERMISSION;
    /* A background process group that reaches for the terminal is stopped
     * rather than obeyed, which is what makes `^Z` at a job and then `bg` do
     * what they do: the shell is not the foreground group, it asks for the
     * terminal anyway, and it is allowed because it is the session's own parent
     * -- see the suppressed test below, which is the one a shell with job
     * control passes. */
    if (process->pgid != pty->foreground) {
        bool suppressed;
        int result =
            posix_signal_suppressed(process, arguments[3], 22, &suppressed);
        if (result != AETHER_OK)
            return result;
        if (!suppressed) {
            if (posix_group_orphaned(process->pgid))
                return AETHER_POSIX_IO_ERROR;
            posix_signal_group(process->pgid, 22);
            return AETHER_INTERRUPTED;
        }
    }
    pty->foreground = (uint32_t)arguments[2];
    ++pty->epoch;
    return AETHER_OK;
}
