/* The console on the screen. */

#include "font.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/device-server.h>
#include <aether/tty.h>
#include <aether/info.h>
#include <aether/kmsg.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdbool.h>

#define REPLY_QUEUE_CAPACITY 8U
/* How long the console sleeps when the log has nothing new. */
#define IDLE_INTERVAL_NS INT64_C(10000000)

struct console {
    aether_handle_t endpoint;
    aether_handle_t queue;
    aether_handle_t session;
    uintptr_t mapping;
    /* The buffer the display server made for us. */
    uint32_t identifier;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint8_t *pixels;
    size_t size;
    /* The text, as a ring of lines that the screen is a window onto. */
    uint32_t columns;
    uint32_t rows;
    uint32_t first;
    uint32_t column;
    uint8_t *text;
    uint32_t *length;
    /* How many lines have ever been started, which is what says how far the
     * screen has to move when the next paint happens, and how many of them have
     * been drawn. */
    uint64_t lines;
    uint64_t painted;
    /* The record number the next read asks for, which is what the log is read
     * by: a record is asked for by its number and one that is not there yet is
     * not there. */
    uint64_t sequence;
    /* Whether the screen is this console's to draw on. It is not, from the
     * moment a compositor takes it until the compositor is gone. */
    bool owned;
    /* Whether the whole screen has to be drawn again whatever the ring says has
     * changed, which is what a screen of a new size needs and what scrolling
     * cannot express. */
    bool repaint;
    bool simple;
    bool failed;
    uint8_t escape;
    uint32_t sleep_word;
};

static struct console console;

static struct {
    aether_handle_t endpoint, queue, channel;
    uintptr_t mapping;
    char cursor[AMBUS_NAME_SIZE];
    bool pending;
    int64_t next_scan;
} bus;

static void log_text(enum aether_log_level level, const char *text,
                     size_t length) {
    (void)aether_log_print(level, text, length);
}

/* A step that did not finish, named with the code it stopped on. */
static void log_failure(const char *step, int result) {
    char line[128];
    size_t at = 0;
    static const char prefix[] = "fbcon: ";
    for (size_t index = 0; index < sizeof(prefix) - 1; ++index)
        line[at++] = prefix[index];
    while (*step != 0 && at < sizeof(line) - 12)
        line[at++] = *step++;
    static const char middle[] = " failed (";
    for (size_t index = 0; index < sizeof(middle) - 1; ++index)
        line[at++] = middle[index];
    if (result < 0)
        line[at++] = '-';
    uint64_t value =
        (uint64_t)(result < 0 ? -(int64_t)result : (int64_t)result);
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0)
        line[at++] = digits[--count];
    line[at++] = ')';
    line[at++] = '\n';
    log_text(AETHER_LOG_ERROR, line, at);
}

/* --- Talking to the display server ---------------------------------------- */

/* Waits for the answer to the last request. */
static int receive_from(struct console *target, aether_handle_t peer,
                        struct aether_display_control *control,
                        aether_handle_t *capability) {
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(5000000000);
    for (;;) {
        struct aether_completion completion;
        int result =
            aether_queue_receive(target->queue, (const void *)target->mapping,
                                 &completion, capability);
        if (result == AETHER_BUSY) {
            if (aether_channel_status(peer) != AETHER_OK) {
                target->failed = true;
                return AETHER_CLOSED;
            }
            if (aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
                target->failed = true;
                return AETHER_TIMED_OUT;
            }
            (void)aether_yield();
            continue;
        }
        if (result != AETHER_OK) {
            target->failed = true;
            return result;
        }
        result = aether_display_decode(&completion, control);
        if (result != AETHER_OK)
            target->failed = true;
        return result;
    }
}

static int receive(aether_handle_t peer, struct aether_display_control *control,
                   aether_handle_t *capability) {
    return receive_from(&console, peer, control, capability);
}

static int ask(uint32_t operation, const uint64_t *arguments,
               struct aether_display_control *control) {
    int result =
        aether_display_request(console.session, operation, 0, arguments);
    if (result != AETHER_OK)
        return result;
    aether_handle_t capability = 0;
    result = receive(console.session, control, &capability);
    /* No request this file sends is answered with a handle. */
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return result;
}

static int connect_display(aether_handle_t endpoint) {
    console.endpoint = endpoint;
    int64_t queue = aether_queue_create(REPLY_QUEUE_CAPACITY);
    if (queue < 0) {
        log_failure("making the reply queue", (int)queue);
        return (int)queue;
    }
    console.queue = (uint64_t)queue;
    int64_t address = aether_queue_map(console.queue, 0, 0);
    if (address < 0) {
        log_failure("mapping the reply queue", (int)address);
        return (int)address;
    }
    console.mapping = (uintptr_t)address;
    int64_t channel = aether_channel_create(console.queue);
    if (channel < 0) {
        log_failure("making the reply channel", (int)channel);
        return (int)channel;
    }
    int result = aether_display_connect(console.endpoint, (uint64_t)channel,
                                        AETHER_DISPLAY_CONSOLE, 1);
    (void)aether_destroy_handle((uint64_t)channel);
    if (result != AETHER_OK) {
        log_failure("asking to connect", result);
        return result;
    }
    struct aether_display_control control;
    aether_handle_t capability = 0;
    /* The connection is waited on through the endpoint, because the session
     * this is waiting for is the answer. */
    result = receive(console.endpoint, &control, &capability);
    if (result != AETHER_OK) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        log_failure("waiting for the connection", result);
        return result;
    }
    if (control.status != AETHER_OK) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        log_failure("the connection was refused", control.status);
        return control.status;
    }
    if (capability == 0) {
        log_failure("the connection carried no session", AETHER_INVALID);
        return AETHER_INVALID;
    }
    console.session = capability;
    return AETHER_OK;
}

static void disconnect_display(struct console *target, bool retire) {
    if (target->session != 0) {
        const uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
        int result = aether_display_request(target->session,
                                            retire ? AETHER_DISPLAY_RETIRE
                                                   : AETHER_DISPLAY_CLOSE,
                                            0, arguments);
        if (retire && result == AETHER_OK) {
            struct aether_display_control control;
            aether_handle_t capability = 0;
            result =
                receive_from(target, target->session, &control, &capability);
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            if (result == AETHER_OK)
                result = control.status;
        }
        if (retire && result != AETHER_OK)
            log_failure("retiring the boot framebuffer", result);
        (void)aether_destroy_handle(target->session);
    }
    if (target->pixels != NULL)
        (void)aether_unmap(0, (uintptr_t)target->pixels, target->size);
    if (target->mapping != 0) {
        const struct aether_queue_header *header = (void *)target->mapping;
        (void)aether_unmap(0, target->mapping, header->mapping_size);
    }
    if (target->queue != 0)
        (void)aether_destroy_handle(target->queue);
    if (target->endpoint != 0)
        (void)aether_destroy_handle(target->endpoint);
}

static int watch_displays(aether_handle_t endpoint) {
    bus.endpoint = endpoint;
    int64_t handle = aether_queue_create(REPLY_QUEUE_CAPACITY);
    if (handle < 0)
        return (int)handle;
    bus.queue = (aether_handle_t)handle;
    int64_t mapping = aether_queue_map(bus.queue, 0, 0);
    if (mapping < 0)
        return (int)mapping;
    bus.mapping = (uintptr_t)mapping;
    handle = aether_channel_create(bus.queue);
    if (handle < 0)
        return (int)handle;
    bus.channel = (aether_handle_t)handle;
    return ambus_watch(bus.endpoint, bus.channel, "display/", 0);
}

static aether_handle_t next_display(bool *simple) {
    if ((!console.session || console.simple) && !bus.pending &&
        aether_clock(AETHER_CLOCK_MONOTONIC) >= bus.next_scan &&
        ambus_enumerate(bus.endpoint, bus.channel, "display/", bus.cursor, 1) ==
            AETHER_OK)
        bus.pending = true;
    struct aether_completion completion;
    aether_handle_t capability = 0;
    if (aether_queue_receive(bus.queue, (void *)bus.mapping, &completion,
                             &capability) != AETHER_OK)
        return 0;
    struct ambus_control control;
    if (ambus_decode(&completion, &control) == AETHER_OK) {
        if (control.operation == AMBUS_NOTICE) {
            bus.next_scan = 0;
        } else if (control.operation == AMBUS_ENUMERATE &&
                   completion.cookie == 1) {
            bus.pending = false;
            if (control.status == AETHER_OK && capability) {
                memcpy(bus.cursor, control.name, sizeof(bus.cursor));
                *simple = memcmp(control.name, "display/simple",
                                 sizeof("display/simple")) == 0;
                return capability;
            }
            /* A registered GPU can gain a usable connector without its bus
             * name changing. Recheck while still using the firmware console. */
            bus.cursor[0] = 0;
            bus.next_scan =
                aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
        }
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return 0;
}

static int make_buffer(void) {
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {
        console.width, console.height, AETHER_DISPLAY_FORMAT_XRGB8888, 0, 0, 0};
    int result = aether_display_request(console.session, AETHER_DISPLAY_CREATE,
                                        0, arguments);
    if (result != AETHER_OK)
        return result;
    struct aether_display_control control;
    aether_handle_t memory = 0;
    result = receive(console.session, &control, &memory);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        return control.status;
    }
    if (memory == 0)
        return AETHER_INVALID;
    uint32_t identifier = (uint32_t)control.arguments[0];
    uint32_t stride = (uint32_t)control.arguments[1];
    size_t size = (size_t)control.arguments[2];
    if (identifier == 0 || control.arguments[0] > UINT32_MAX ||
        control.arguments[1] > UINT32_MAX || control.arguments[2] > SIZE_MAX ||
        (uint64_t)stride < (uint64_t)console.width * 4U ||
        (uint64_t)stride * console.height > size) {
        (void)aether_destroy_handle(memory);
        return AETHER_INVALID;
    }
    int64_t mapped = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    (void)aether_destroy_handle(memory);
    if (mapped < 0) {
        uint64_t release_arguments[AETHER_DISPLAY_SLOTS] = {identifier};
        (void)ask(AETHER_DISPLAY_DESTROY, release_arguments, &control);
        return (int)mapped;
    }
    console.identifier = identifier;
    console.stride = stride;
    console.size = size;
    console.pixels = (void *)(uintptr_t)mapped;
    return AETHER_OK;
}

/* Hands the rows that changed to the device and waits for it to have them. */
static int show(uint32_t y, uint32_t height) {
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {console.identifier, 0,      y,
                                                console.width,      height, 0};
    struct aether_display_control control;
    int result = ask(AETHER_DISPLAY_PRESENT, arguments, &control);
    return result == AETHER_OK ? control.status : result;
}

static int claim_screen(void) {
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {
        console.identifier, 0, 0, 0, 0, 0};
    struct aether_display_control control;
    int result = ask(AETHER_DISPLAY_SCANOUT, arguments, &control);
    return result == AETHER_OK ? control.status : result;
}

/* --- The screen changing size --------------------------------------------- */

/* The size the display server says the screen is now. */
static int screen_size(uint32_t *width, uint32_t *height) {
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    struct aether_display_control control;
    int result = ask(AETHER_DISPLAY_INFO, arguments, &control);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK)
        return control.status;
    *width = (uint32_t)control.arguments[1];
    *height = (uint32_t)control.arguments[2];
    return AETHER_OK;
}

/* How many whole cells a screen of this size holds, which is the only thing
 * about it this console can act on: two sizes that round to the same cells are
 * the same screen as far as a fixed font is concerned. */
static void geometry_of(uint32_t width, uint32_t height, uint32_t *columns,
                        uint32_t *rows) {
    *columns = width / FONT_WIDTH;
    *rows = height / FONT_HEIGHT;
}

static bool geometry_matches(uint32_t width, uint32_t height) {
    uint32_t columns = 0;
    uint32_t rows = 0;
    geometry_of(width, height, &columns, &rows);
    return columns == console.columns && rows == console.rows;
}

/* Says so when the screen changes size, because the sizes are the one fact
 * about this server that nothing else on the machine can see: the console is
 * the only client of the display that redraws itself, and a screen that came
 * back the wrong size would otherwise be a screen with no account of why. */
static void log_screen(uint32_t width, uint32_t height) {
    char line[64];
    size_t at = 0;
    static const char prefix[] = "fbcon: the screen is now ";
    for (size_t index = 0; index < sizeof(prefix) - 1; ++index)
        line[at++] = prefix[index];
    uint32_t numbers[2] = {width, height};
    for (unsigned int which = 0; which < 2; ++which) {
        uint32_t value = numbers[which];
        char digits[10];
        size_t count = 0;
        do {
            digits[count++] = (char)('0' + value % 10U);
            value /= 10U;
        } while (value != 0);
        while (count != 0)
            line[at++] = digits[--count];
        line[at++] = which == 0 ? 'x' : '\n';
    }
    log_text(AETHER_LOG_INFO, line, at);
}

/* Makes the console's buffer fit a screen of a new size. */
static int resize(uint32_t width, uint32_t height) {
    uint32_t columns = 0;
    uint32_t rows = 0;
    geometry_of(width, height, &columns, &rows);
    if (columns == 0 || rows == 0)
        return AETHER_INVALID;
    /* Store the length vector and all cells in a single allocation.
     * Carry the newest visible rows over, bottom aligned. The caller owns
     * the previous allocation until the display switch commits. */
    uint32_t *length = ucalloc(rows, sizeof(*length) + columns);
    if (!length)
        return AETHER_NO_MEMORY;
    uint8_t *text = (uint8_t *)(length + rows);
    for (uint32_t back = 0; back < rows && back < console.rows; ++back) {
        uint32_t from = (console.first + console.rows - back) % console.rows;
        uint32_t to = rows - 1 - back;
        length[to] =
            console.length[from] < columns ? console.length[from] : columns;
        memcpy(text + (size_t)to * columns,
               console.text + (size_t)from * console.columns, length[to]);
    }
    uint32_t old_identifier = console.identifier;
    uint8_t *old_pixels = console.pixels;
    size_t old_size = console.size;
    uint32_t old_columns = console.columns;
    uint32_t old_rows = console.rows;
    console.columns = columns;
    console.rows = rows;
    console.width = columns * FONT_WIDTH;
    console.height = rows * FONT_HEIGHT;
    int result = make_buffer();
    if (result != AETHER_OK) {
        /* A screen that cannot be re-made is better left showing the old one
         * than left blank, and the size it has is the size the next attempt
         * will try again from. */
        ufree(length);
        console.columns = old_columns;
        console.rows = old_rows;
        console.width = old_columns * FONT_WIDTH;
        console.height = old_rows * FONT_HEIGHT;
        return result;
    }
    console.text = text;
    console.length = length;
    console.first = rows - 1;
    if (console.column > columns)
        console.column = columns;
    log_screen(console.width, console.height);
    (void)memset(console.pixels, 0, console.size);
    console.owned = claim_screen() == AETHER_OK;
    console.painted = console.lines;
    console.repaint = true;
    if (old_pixels != NULL)
        (void)aether_unmap(0, (uintptr_t)old_pixels, old_size);
    if (old_identifier != 0) {
        uint64_t arguments[AETHER_DISPLAY_SLOTS] = {
            old_identifier, 0, 0, 0, 0, 0};
        struct aether_display_control control;
        (void)ask(AETHER_DISPLAY_DESTROY, arguments, &control);
    }
    return AETHER_OK;
}

/* --- Drawing -------------------------------------------------------------- */

/* One cell: eight rows of eight pixels, of which the left five carry the letter
 * and the rest is the gap that keeps two letters from running into each other.
 */
static void draw_cell(uint32_t column, uint32_t row, uint8_t character) {
    const uint8_t *glyph = &font_glyphs[(FONT_LAST - FONT_FIRST) * FONT_HEIGHT];
    if (character >= FONT_FIRST && character <= FONT_LAST)
        glyph = &font_glyphs[(character - FONT_FIRST) * FONT_HEIGHT];
    uint8_t *cell = console.pixels +
                    (size_t)row * FONT_HEIGHT * console.stride +
                    (size_t)column * FONT_WIDTH * 4U;
    for (unsigned int line = 0; line < FONT_HEIGHT; ++line) {
        uint8_t bits = glyph[line];
        uint8_t *pixel = cell + (size_t)line * console.stride;
        for (unsigned int index = 0; index < FONT_WIDTH; ++index) {
            bool set = index < FONT_GLYPH_WIDTH &&
                       (bits & (1U << (FONT_GLYPH_WIDTH - 1U - index))) != 0;
            uint8_t level = set ? 0xd0U : 0x00U;
            pixel[index * 4U + 0U] = level;
            pixel[index * 4U + 1U] = level;
            pixel[index * 4U + 2U] = level;
            pixel[index * 4U + 3U] = 0U;
        }
    }
}

/* Moves a block of pixels up over itself, which is what scrolling is. */
static void scroll_up(uint8_t *destination, const uint8_t *source,
                      size_t length) {
    for (size_t index = 0; index < length; ++index)
        destination[index] = source[index];
}

/* Which line the screen row `row` is showing, counted from the top. */
static uint32_t slot_of(uint32_t row) {
    uint32_t back = console.rows - 1U - row;
    return (console.first + console.rows - back) % console.rows;
}

static void paint_row(uint32_t row) {
    uint32_t slot = slot_of(row);
    for (uint32_t column = 0; column < console.columns; ++column) {
        uint8_t character =
            column < console.length[slot]
                ? console.text[(size_t)slot * console.columns + column]
                : ' ';
        draw_cell(column, row, character);
    }
}

/* Draws the screen the text ring describes, and hands what changed to the
 * device. */
static int paint(void) {
    /* Drawing into a buffer nobody is showing is work thrown away, and a screen
     * that is not ours is a screen that has to be drawn from the top when it
     * is. */
    if (!console.owned) {
        console.painted = 0;
        return AETHER_DENIED;
    }
    uint64_t started = console.lines - console.painted;
    uint32_t first = 0;
    /* Whether the screen moved rather than merely grew. */
    bool moved = true;
    if (console.repaint) {
        /* A screen of a new size has nothing on it in common with the old one,
         * so nothing is scrolled: every row is drawn and the whole of it is
         * handed over. */
        console.repaint = false;
        first = 0;
    } else if (started >= console.rows) {
        first = 0;
    } else if (started != 0) {
        size_t shift = (size_t)started * FONT_HEIGHT * console.stride;
        size_t total = (size_t)console.rows * FONT_HEIGHT * console.stride;
        scroll_up(console.pixels, console.pixels + shift, total - shift);
        /* Input may have filled the old last row before the first newline.
         * Redraw it at its new position along with the newly added rows. */
        first = console.rows - (uint32_t)started - 1U;
    } else {
        /* Nothing was started, so the only thing that can have changed is the
         * end of the line being written -- and that is one row, in place. */
        first = console.rows - 1U;
        moved = false;
    }
    for (uint32_t row = first; row < console.rows; ++row)
        paint_row(row);
    console.painted = console.lines;
    uint32_t top = moved ? 0 : first;
    uint32_t height = (console.rows - top) * FONT_HEIGHT;
    int result = height ? show(top * FONT_HEIGHT, height) : AETHER_OK;
    if (result == AETHER_DENIED) {
        console.owned = false;
        console.repaint = true;
    }
    return result;
}

/* --- The text ------------------------------------------------------------- */

static void start_line(void) {
    console.column = 0;
    console.first = (console.first + 1U) % console.rows;
    console.length[console.first] = 0;
    console.lines++;
}

/* Puts one character at the cursor, moving to the next line when the line is
 * full, which is what makes a long message wrap instead of being cut. */
static void put_character(uint8_t character) {
    if (console.column >= console.columns)
        start_line();
    uint32_t slot = console.first;
    console.text[(size_t)slot * console.columns + console.column] = character;
    console.column++;
    if (console.column > console.length[slot])
        console.length[slot] = console.column;
}

static void put_tab(void) {
    uint32_t next = (console.column + 8U) & ~7U;
    if (next > console.columns)
        next = console.columns;
    while (console.column < next)
        put_character(' ');
}

/* The bytes of a message, with the escapes taken out. */
static void put_message(const uint8_t *text, size_t length) {
    size_t index = 0;
    while (index < length) {
        uint8_t byte = text[index++];
        if (console.escape != 0) {
            if (console.escape == 1)
                console.escape = byte == '[' ? 2 : byte == ']' ? 3 : 0;
            else if (console.escape == 2 && byte >= 0x40U && byte <= 0x7eU)
                console.escape = 0;
            else if (console.escape == 3)
                console.escape = byte == 7 ? 0 : byte == 0x1bU ? 4 : 3;
            else if (console.escape == 4)
                console.escape = byte == '\\' ? 0 : 3;
            continue;
        }
        if (byte == 0x1bU) {
            console.escape = 1;
            continue;
        }
        if (byte == '\n') {
            start_line();
            continue;
        }
        if (byte == '\r') {
            console.column = 0;
            continue;
        }
        if (byte == '\t') {
            put_tab();
            continue;
        }
        if (byte == 0x08U) {
            if (console.column != 0)
                console.column--;
            continue;
        }
        if (byte < 0x20U || byte == 0x7fU)
            continue;
        put_character(byte);
    }
}

/* --- The log -------------------------------------------------------------- */

static bool drain_log(void) {
    struct aether_kmsg msg;
    bool drew = false;
    for (unsigned int pass = 0; pass < console.rows; ++pass) {
        if (aether_kmsg_next(&console.sequence, &msg))
            break;
        put_message((const uint8_t *)msg.text, msg.length);
        drew = true;
    }
    if (drew)
        paint();
    return drew;
}

/* Follows the screen when the host changes its size. */
static void follow_screen(void) {
    uint32_t width = 0;
    uint32_t height = 0;
    if (screen_size(&width, &height) != AETHER_OK)
        return;
    if (console.identifier != 0 && geometry_matches(width, height))
        return;
    uint32_t *previous = console.length;
    if (resize(width, height) != AETHER_OK)
        return;
    ufree(previous);
    /* Nothing on the screen is what the new one should be showing, so the
     * whole of it is drawn rather than the rows the ring says have changed. */
    paint();
}

static int switch_display(aether_handle_t endpoint, bool simple) {
    struct console old = console;
    struct console *previous = &old;
    console.endpoint = console.queue = console.session = 0;
    console.mapping = 0;
    console.identifier = 0;
    console.pixels = NULL;
    console.size = 0;
    console.owned = false;
    console.failed = false;
    int result = connect_display(endpoint);
    uint32_t width = 0, height = 0;
    if (result == AETHER_OK)
        result = screen_size(&width, &height);
    if (result == AETHER_OK)
        result = resize(width, height);
    if (result == AETHER_OK)
        result = paint();
    /* A compositor may own the GPU before the console connects. Release the
     * firmware framebuffer and wait on the GPU for ownership in that case. */
    if (result == AETHER_DENIED && !simple && console.session != 0)
        result = AETHER_OK;
    if (result != AETHER_OK) {
        disconnect_display(&console, false);
        if (console.length != previous->length)
            ufree(console.length);
        console = *previous;
    } else {
        console.simple = simple;
        if (console.length != previous->length)
            ufree(previous->length);
        disconnect_display(previous, previous->simple && !simple);
        if (previous->simple && !simple) {
            static const char switched[] =
                "fbcon: switched from simple to GPU\n";
            log_text(AETHER_LOG_INFO, switched, sizeof(switched) - 1);
        }
        if (console.owned) {
            static const char ready[] = "fbcon: the log is on the screen\n";
            log_text(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
        }
    }
    return result;
}

/* Interactive output uses a private data channel, never the kernel log. */
static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)capacity;
    return (peer->features & TTY_OUTPUT) && key == TTY_OUTPUT &&
                   direction == DEVICE_TO_DRIVER
               ? AETHER_OK
               : AETHER_DENIED;
}

static int geometry(struct device_peer *peer, struct device_rpc *rpc,
                    const struct device_cap *offer, struct device_cap *out) {
    (void)peer;
    (void)out;
    if (rpc->method != CONSOLE_GEOMETRY || offer->handle)
        return AETHER_NOT_SUPPORTED;
    rpc->arg[0] = console.columns;
    rpc->arg[1] = console.rows;
    return AETHER_OK;
}

static int render(struct device_server *terminal, aether_handle_t registry) {
    static const struct device_ops ops = {.protocol = CONSOLE_PROTOCOL,
                                          .features = TTY_OUTPUT,
                                          .attach = attach,
                                          .control = geometry};
    if (!terminal->port.queue)
        return device_server_open(terminal, registry, "console/framebuffer",
                                  &ops);
    int status = device_server_poll(terminal);
    if (status)
        return status;
    bool changed = false;
    for (struct device_peer *peer = terminal->peers; peer; peer = peer->next) {
        struct device_lane *lane = peer->lanes;
        if (!lane)
            continue;
        void *data;
        size_t bytes;
        if (!device_span(lane, &data, &bytes)) {
            put_message(data, bytes);
            (void)device_advance(lane, bytes);
            changed = true;
        }
    }
    if (changed && console.owned && console.identifier)
        (void)paint();
    return AETHER_OK;
}

/* --- Entry ---------------------------------------------------------------- */

static void sleep_briefly(void) {
    uint64_t deadline =
        (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + IDLE_INTERVAL_NS);
    (void)aether_futex_wait(&console.sleep_word, 0, deadline);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int result = watch_displays(bootstrap->endpoint);
    if (result != AETHER_OK)
        return result;
    struct device_server terminal = {0};
    console.lines = 1;
    for (;;) {
        bool simple = false;
        aether_handle_t endpoint = next_display(&simple);
        if (endpoint != 0) {
            if (console.session == 0 || (console.simple && !simple)) {
                (void)switch_display(endpoint, simple);
            } else {
                (void)aether_destroy_handle(endpoint);
            }
        }
        if (console.session == 0) {
            sleep_briefly();
            continue;
        }
        if (console.failed ||
            aether_channel_status(console.session) != AETHER_OK) {
            disconnect_display(&console, false);
            console.endpoint = console.queue = console.session = 0;
            console.mapping = 0;
            console.pixels = NULL;
            console.identifier = 0;
            console.size = 0;
            console.owned = false;
            bus.cursor[0] = 0;
            bus.next_scan = 0;
            continue;
        }
        if (!drain_log() || console.identifier == 0)
            follow_screen();
        result = render(&terminal, bootstrap->endpoint);
        if (result)
            return result;
        /* A console that does not own the screen asks for it back while there
         * is nothing else to do. */
        if (!console.owned && console.identifier != 0 &&
            claim_screen() == AETHER_OK) {
            console.owned = true;
            /* Nothing drawn while the screen was somebody else's is on it, so
             * the whole of it is drawn again rather than the last row. */
            console.repaint = true;
            paint();
        }
        sleep_briefly();
    }
}
