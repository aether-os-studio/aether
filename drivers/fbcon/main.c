/* The console on the screen. */

#include "font.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define MAX_COLUMNS 256U
#define MAX_ROWS 128U
#define REPLY_QUEUE_CAPACITY 8U
/* How much of a burst is drawn at once. */
#define DRAIN_LIMIT 4096U
/* How long the console sleeps when the log has nothing new. */
#define IDLE_INTERVAL_NS INT64_C(50000000)

/* A record of the log is "<priority>,<sequence>,<usec>,-;<text>", which is what
 * /dev/kmsg hands a reader; the text is what is drawn and the sequence is what
 * the next read asks from. */
#define RECORD_MAX AETHER_INFO_KMSG_MAX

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
    uint8_t text[MAX_ROWS][MAX_COLUMNS];
    uint16_t length[MAX_ROWS];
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
    uint32_t sleep_word;
};

static struct console console;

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
static int receive(aether_handle_t peer, struct aether_display_control *control,
                   aether_handle_t *capability) {
    for (;;) {
        struct aether_completion completion;
        int result =
            aether_queue_receive(console.queue, (const void *)console.mapping,
                                 &completion, capability);
        if (result == AETHER_BUSY) {
            if (aether_channel_status(peer) != AETHER_OK)
                return AETHER_CLOSED;
            (void)aether_yield();
            continue;
        }
        if (result != AETHER_OK)
            return result;
        return aether_display_decode(&completion, control);
    }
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

static int connect_display(aether_handle_t bus) {
    int64_t endpoint = ambus_resolve(bus, "display/0", INT64_C(5000000000));
    if (endpoint < 0) {
        log_failure("resolving the display", (int)endpoint);
        return (int)endpoint;
    }
    console.endpoint = (uint64_t)endpoint;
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
        log_failure("waiting for the connection", result);
        return result;
    }
    if (control.status != AETHER_OK) {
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
    console.identifier = (uint32_t)control.arguments[0];
    console.stride = (uint32_t)control.arguments[1];
    console.size = (size_t)control.arguments[2];
    int64_t mapped = aether_map_any(0, memory, 0, console.size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    (void)aether_destroy_handle(memory);
    if (mapped < 0)
        return (int)mapped;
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
    if (*columns > MAX_COLUMNS)
        *columns = MAX_COLUMNS;
    if (*rows > MAX_ROWS)
        *rows = MAX_ROWS;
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
    uint32_t old_identifier = console.identifier;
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
        console.columns = old_columns;
        console.rows = old_rows;
        console.width = old_columns * FONT_WIDTH;
        console.height = old_rows * FONT_HEIGHT;
        return result;
    }
    log_screen(console.width, console.height);
    (void)memset(console.pixels, 0, console.size);
    console.owned = claim_screen() == AETHER_OK;
    console.painted = console.lines;
    console.repaint = true;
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
    return (console.first + MAX_ROWS - back % MAX_ROWS) % MAX_ROWS;
}

static void paint_row(uint32_t row) {
    uint32_t slot = slot_of(row);
    for (uint32_t column = 0; column < console.columns; ++column) {
        uint8_t character =
            column < console.length[slot] ? console.text[slot][column] : ' ';
        draw_cell(column, row, character);
    }
}

/* Draws the screen the text ring describes, and hands what changed to the
 * device. */
static void paint(void) {
    /* Drawing into a buffer nobody is showing is work thrown away, and a screen
     * that is not ours is a screen that has to be drawn from the top when it
     * is. */
    if (!console.owned) {
        console.painted = 0;
        return;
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
        first = console.rows - (uint32_t)started;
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
    if (height != 0)
        (void)show(top * FONT_HEIGHT, height);
}

/* --- The text ------------------------------------------------------------- */

static void start_line(void) {
    console.column = 0;
    console.first = (console.first + 1U) % MAX_ROWS;
    console.length[console.first] = 0;
    console.lines++;
}

/* Puts one character at the cursor, moving to the next line when the line is
 * full, which is what makes a long message wrap instead of being cut. */
static void put_character(uint8_t character) {
    if (console.column >= console.columns)
        start_line();
    uint32_t slot = console.first;
    console.text[slot][console.column] = character;
    console.column++;
    if (console.column > console.length[slot])
        console.length[slot] = (uint16_t)console.column;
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
        if (byte == 0x1bU) {
            /* A sequence runs to a byte in the range that ends one. */
            if (index < length && text[index] == '[') {
                index++;
                while (index < length &&
                       (text[index] < 0x40U || text[index] > 0x7eU))
                    index++;
                if (index < length)
                    index++;
            } else if (index < length) {
                index++;
            }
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

/* The sequence a record names, which is what the next read asks from. */
static uint64_t record_sequence(const char *record, size_t length) {
    size_t index = 0;
    while (index < length && record[index] != ',')
        index++;
    if (index == length)
        return 0;
    index++;
    uint64_t value = 0;
    while (index < length && record[index] >= '0' && record[index] <= '9') {
        value = value * 10U + (uint64_t)(record[index] - '0');
        index++;
    }
    return value;
}

/* Where the text of a record begins, which is just past the `;` that ends its
 * fields. */
static bool record_text(const char *record, size_t length, size_t *at) {
    for (size_t index = 0; index < length; ++index) {
        if (record[index] == ';') {
            *at = index + 1U;
            return true;
        }
    }
    return false;
}

/* Reads everything the log has that has not been drawn. */
static bool drain_log(void) {
    static char record[RECORD_MAX];
    bool drew = false;
    for (unsigned int pass = 0; pass < DRAIN_LIMIT; ++pass) {
        if (!aether_get_kernel_info(AETHER_INFO_KMSG_PENDING, console.sequence,
                                    NULL, 0))
            break;
        int64_t length = aether_get_kernel_info(
            AETHER_INFO_KMSG, console.sequence, record, sizeof(record));
        if (length <= 0)
            break;
        uint64_t sequence = record_sequence(record, (size_t)length);
        /* A record that came back numbered before the one that was asked for
         * means the reader and the log are not talking about the same records
         * and nothing after this would be worth drawing. */
        if (sequence == 0 || sequence < console.sequence)
            break;
        size_t at = 0;
        if (record_text(record, (size_t)length, &at))
            put_message((const uint8_t *)record + at, (size_t)length - at);
        /* What the read returns is the record that was asked for, so the one
         * to ask for next is the one after it. */
        console.sequence = sequence + 1;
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
    if (geometry_matches(width, height))
        return;
    if (resize(width, height) != AETHER_OK)
        return;
    /* Nothing on the screen is what the new one should be showing, so the
     * whole of it is drawn rather than the rows the ring says have changed. */
    paint();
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
    int result = connect_display(bootstrap->endpoint);
    /* A machine with no display server has nothing to draw on, which is not a
     * reason to hold up the boot: a server that exited would be restarted into
     * the same answer. */
    if (result != AETHER_OK) {
        static const char absent[] = "fbcon: no display server to draw on\n";
        log_text(AETHER_LOG_INFO, absent, sizeof(absent) - 1);
        return AETHER_OK;
    }
    uint32_t width = 0;
    uint32_t height = 0;
    result = screen_size(&width, &height);
    if (result != AETHER_OK)
        return result;
    /* The screen is used in whole cells: a wide screen is not made wider by
     * the columns that do not fit a letter, they are simply not drawn on. */
    geometry_of(width, height, &console.columns, &console.rows);
    if (console.columns == 0 || console.rows == 0)
        return AETHER_INVALID;
    console.width = console.columns * FONT_WIDTH;
    console.height = console.rows * FONT_HEIGHT;
    /* Said out loud because it is the number everything after this is laid out
     * against, and because the screen this console is given is not always the
     * one the GPU driver reported when it came up: the host sizes its window
     * after that, and the two answers can differ. */
    log_screen(console.width, console.height);
    result = make_buffer();
    if (result != AETHER_OK)
        return result;
    /* One line to begin with, so that the first paint has somewhere to put the
     * text that is already arriving. */
    console.lines = 1;
    console.painted = 0;
    (void)memset(console.pixels, 0, console.size);
    for (uint32_t row = 0; row < MAX_ROWS; ++row)
        console.length[row] = 0;
    /* The screen may already belong to a compositor, and a refusal is not a
     * failure: the log is still read, so that the screen is right from the
     * moment it is given back. */
    console.owned = claim_screen() == AETHER_OK;
    static const char ready[] = "fbcon: the log is on the screen\n";
    log_text(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    for (;;) {
        if (!drain_log())
            follow_screen();
        /* A console that does not own the screen asks for it back while there
         * is nothing else to do. */
        if (!console.owned && claim_screen() == AETHER_OK) {
            console.owned = true;
            /* Nothing drawn while the screen was somebody else's is on it, so
             * the whole of it is drawn again rather than the last row. */
            console.painted = 0;
            paint();
        }
        sleep_briefly();
    }
}
