#include "tty.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct terminal tty = {.mode = TTY_DEFAULT, .columns = 80, .rows = 24};

void buffer_free(struct buffer *buffer) {
    ufree(buffer->data);
    *buffer = (struct buffer){0};
}

void buffer_consume(struct buffer *b, size_t size) {
    b->begin += size;
    if (b->begin == b->end) {
        b->begin = b->end = 0;
        if (b->allocated > AETHER_PAGE_SIZE)
            buffer_free(b);
    }
}

static int room(struct buffer *b, size_t extra) {
    if (extra <= b->allocated - b->end)
        return AETHER_OK;
    if (b->begin) {
        memmove(b->data, b->data + b->begin, b->end - b->begin);
        b->end -= b->begin;
        b->begin = 0;
    }
    if (extra > SIZE_MAX - b->end)
        return AETHER_LIMIT;
    size_t capacity = b->allocated ? b->allocated : 128;
    while (capacity < b->end + extra) {
        if (capacity > SIZE_MAX / 2)
            return AETHER_LIMIT;
        capacity *= 2;
    }
    if (capacity == b->allocated)
        return AETHER_OK;
    uint8_t *next = urealloc(b->data, capacity);
    if (!next)
        return AETHER_NO_MEMORY;
    b->data = next;
    b->allocated = capacity;
    return AETHER_OK;
}

int tty_emit(const uint8_t *text, size_t length) {
    struct buffer *out = &tty.output;
    if (length > SIZE_MAX / 2)
        return AETHER_LIMIT;
    int status = room(out, 2 * length);
    if (status)
        return status;
    for (size_t i = 0; i < length; ++i) {
        if (text[i] == '\n' && (tty.mode & TTY_CRLF))
            out->data[out->end++] = '\r';
        out->data[out->end++] = text[i];
    }
    return AETHER_OK;
}

static int erase(void) {
    struct buffer *edit = &tty.edit;
    if (!edit->end)
        return AETHER_OK;
    do {
        --edit->end;
    } while (edit->end && (edit->data[edit->end] & 0xc0U) == 0x80U);
    return (tty.mode & TTY_ECHO) ? tty_emit((const uint8_t *)"\b \b", 3)
                                 : AETHER_OK;
}

int tty_byte(uint8_t byte) {
    struct buffer *edit = &tty.edit, *in = &tty.input;
    bool canonical = (tty.mode & TTY_CANONICAL) != 0;
    bool interrupt = byte == 3 && (tty.mode & TTY_SIGNALS);
    if ((tty.mode & TTY_ICRNL) && byte == '\r')
        byte = '\n';
    if (canonical) {
        if (byte == 127 || byte == '\b')
            return erase();
        if (byte == 21 || byte == 23) {
            bool word = false;
            while (edit->end) {
                bool space = edit->data[edit->end - 1] == ' ';
                if (byte == 23 && word && space)
                    break;
                word |= !space;
                int result = erase();
                if (result)
                    return result;
            }
            return AETHER_OK;
        }
    }
    if (interrupt) {
        edit->end = 0;
        buffer_consume(in, in->end - in->begin);
        if (tty.watcher && !tty.hidden) {
            struct device_lane *lane =
                device_lane_find(tty.watcher->lanes, TTY_EVENTS);
            if (lane) {
                struct tty_events *events = lane->mapping;
                atomic_store(&events->interrupt, 1);
                aether_futex_wake((const uint32_t *)&events->interrupt,
                                  UINT32_MAX);
                return tty.mode & TTY_ECHO
                           ? tty_emit((const uint8_t *)"^C\n", 3)
                           : AETHER_OK;
            }
        }
    }
    int status = room(edit, 1);
    if (status)
        return status;
    edit->data[edit->end++] = byte;
    if (tty.mode & TTY_ECHO) {
        if (interrupt)
            status = tty_emit((const uint8_t *)"^C\n", 3);
        else if (byte != 4)
            status = tty_emit(&byte, 1);
        if (status)
            return status;
    }
    if (!canonical || interrupt || byte == '\n' || byte == 4) {
        status = room(in, edit->end);
        if (status)
            return status;
        memcpy(in->data + in->end, edit->data, edit->end);
        in->end += edit->end;
        if (tty.hidden)
            memset(edit->data, 0, edit->end);
        buffer_consume(edit, edit->end);
    }
    return AETHER_OK;
}

/* US keyboard, indexed by the key codes common to PS/2 and HID. */
static const char plain[] = "\0\0331234567890-=\177\tqwertyuiop[]\n\0asdfghjkl;"
                            "'\140\0\\zxcvbnm,./\0*\0 ";
static const char shifted[] =
    "\0\033!@#$%^&*()_+\177\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
_Static_assert(sizeof(plain) == sizeof(shifted) && sizeof(plain) == 59,
               "mapping through KEY_SPACE");

int tty_key(struct keyboard *k, const struct aether_input_sample *sample) {
    if (sample->flags & AETHER_INPUT_LOST)
        *k = (struct keyboard){0};
    if (sample->event.type != AETHER_INPUT_EV_KEY)
        return AETHER_OK;
    uint16_t code = sample->event.code;
    bool down = sample->event.value != 0;
    if (code == 42 || code == 54 || code == 29 || code == 97) {
        uint8_t *mods = code == 42 || code == 54 ? &k->shift : &k->control;
        uint8_t mask = code == 42 || code == 29 ? 1 : 2;
        *mods = down ? (uint8_t)(*mods | mask) : (uint8_t)(*mods & ~mask);
        return AETHER_OK;
    }
    if (code == 58 && sample->event.value == 1)
        k->caps = !k->caps;
    if (!down || code >= sizeof(plain) || !plain[code])
        return AETHER_OK;
    bool letter = plain[code] >= 'a' && plain[code] <= 'z';
    bool upper = (k->shift != 0) ^ (letter && k->caps);
    uint8_t byte = (uint8_t)(upper ? shifted[code] : plain[code]);
    if (k->control && letter)
        byte &= 31U;
    return tty_byte(byte);
}
