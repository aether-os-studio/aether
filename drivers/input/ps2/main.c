/* The PS/2 controller: a keyboard and a mouse behind two I/O ports. */

#include <aether/ddi.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/device.h>
#include <aether/input-server.h>
#include <aether/io.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>
#include <stdint.h>

/* --- The controller's ports and what goes through them ------------------- */

#define PS2_DATA 0x60U
#define PS2_STATUS 0x64U
#define PS2_COMMAND 0x64U

#define PS2_STATUS_OUTPUT 0x01U
#define PS2_STATUS_INPUT 0x02U
/* Set on a byte that came from the mouse. */
#define PS2_STATUS_AUX 0x20U

#define PS2_CMD_READ_CONFIG 0x20U
#define PS2_CMD_WRITE_CONFIG 0x60U
#define PS2_CMD_DISABLE_AUX 0xA7U
#define PS2_CMD_ENABLE_AUX 0xA8U
#define PS2_CMD_DISABLE_FIRST 0xADU
#define PS2_CMD_ENABLE_FIRST 0xAEU
/* "The byte after this one is not for you, it is for the mouse." The mouse has
 * its own command set and the controller has no second command port, so a
 * command meant for the mouse is announced on 0x64 and then written to 0x60
 * exactly as a keyboard's would be. */
#define PS2_CMD_WRITE_AUX 0xD4U

#define PS2_DEV_ACK 0xFAU
/* "I did not understand that, say it again." A device sends this instead of an
 * acknowledgement when the byte it received was mangled, which is the one
 * failure a device reports rather than one this driver has to guess at. */
#define PS2_DEV_RESEND 0xFEU
#define PS2_DEV_ENABLE 0xF4U
/* Setting the sample rate, and reading which device it is. */
#define PS2_DEV_SET_RATE 0xF3U
#define PS2_DEV_GET_ID 0xF2U
/* The id a mouse answers `0xF2` with once it is sending four-byte packets. */
#define PS2_MOUSE_ID_WHEEL 0x03U
/* What the sample rate is left at. */
#define PS2_MOUSE_RATE 100U

#define PS2_CONFIG_FIRST_IRQ 0x01U
#define PS2_CONFIG_FIRST_CLOCK 0x10U
#define PS2_CONFIG_SYSTEM 0x04U
#define PS2_CONFIG_SECOND_IRQ 0x02U
#define PS2_CONFIG_SECOND_CLOCK 0x20U
/* Set means the controller translates, which is the one bit of this byte whose
 * meaning is worth saying out loud: a keyboard speaks set 2, and with this bit
 * set the controller turns that into the set 1 the table below decodes. */
#define PS2_CONFIG_TRANSLATE 0x40U

/* How many times to look at a port before deciding it is not going to answer.
 */
#define PS2_SPIN 100000U

static void log_text(enum aether_log_level level, const char *text) {
    (void)aether_log_print(level, text, strlen(text));
}

/* The event codes, which are evdev's: what a device reports has to be the same
 * numbers a compositor's tables are written against, so nothing here is
 * renamed. */
#define EV_SYN 0U
#define EV_KEY 1U
#define EV_REL 2U
#define SYN_REPORT 0U
#define REL_X 0U
#define REL_Y 1U
/* The wheel, which is not an axis: its number is how far the wheel turned in
 * this report, and its sign is which way -- positive away from the user, which
 * is what a compositor reads as "scroll up". */
#define REL_WHEEL 8U
#define BTN_LEFT 0x110U
#define BTN_RIGHT 0x111U
#define BTN_MIDDLE 0x112U

static int keyboard_id = -1, mouse_id = -1;

/* --- Talking to the controller ------------------------------------------- */

static bool input_clear(void) {
    for (unsigned int spin = 0; spin < PS2_SPIN; ++spin)
        if ((aether_io_read8(PS2_STATUS) & PS2_STATUS_INPUT) == 0)
            return true;
    return false;
}

static bool write_command(uint8_t command) {
    if (!input_clear())
        return false;
    aether_io_write8(PS2_COMMAND, command);
    return true;
}

static bool write_data(uint8_t value) {
    if (!input_clear())
        return false;
    aether_io_write8(PS2_DATA, value);
    return true;
}

/* Waits for a byte and says which port produced it. */
static bool read_byte(uint8_t *status, uint8_t *value) {
    for (unsigned int spin = 0; spin < PS2_SPIN; ++spin) {
        uint8_t seen = aether_io_read8(PS2_STATUS);
        if ((seen & PS2_STATUS_OUTPUT) != 0) {
            *status = seen;
            *value = aether_io_read8(PS2_DATA);
            return true;
        }
    }
    return false;
}

/* Reads and throws away whatever is waiting, so that the setup below is not
 * reading a byte the keyboard sent while the ports were still enabled. */
static void flush(void) {
    for (unsigned int spin = 0; spin < PS2_SPIN; ++spin) {
        if ((aether_io_read8(PS2_STATUS) & PS2_STATUS_OUTPUT) == 0)
            return;
        (void)aether_io_read8(PS2_DATA);
    }
}

/* --- What a byte means --------------------------------------------------- */

/* Scancode set 1 to Linux keycodes, for the byte a key sends when it goes down.
 */
static const uint16_t set1_keymap[0x59] = {
    [0x01] = 1, /* KEY_ESC */
    [0x02] = 2,
    [0x03] = 3,
    [0x04] = 4,
    [0x05] = 5,
    [0x06] = 6,
    [0x07] = 7,
    [0x08] = 8,
    [0x09] = 9,
    [0x0a] = 10,
    [0x0b] = 11, /* KEY_0 */
    [0x0c] = 12, /* KEY_MINUS */
    [0x0d] = 13, /* KEY_EQUAL */
    [0x0e] = 14, /* KEY_BACKSPACE */
    [0x0f] = 15, /* KEY_TAB */
    [0x10] = 16,
    [0x11] = 17,
    [0x12] = 18,
    [0x13] = 19,
    [0x14] = 20,
    [0x15] = 21,
    [0x16] = 22,
    [0x17] = 23,
    [0x18] = 24,
    [0x19] = 25, /* KEY_Q through KEY_P */
    [0x1a] = 26, /* KEY_LEFTBRACE */
    [0x1b] = 27, /* KEY_RIGHTBRACE */
    [0x1c] = 28, /* KEY_ENTER */
    [0x1d] = 29, /* KEY_LEFTCTRL */
    [0x1e] = 30,
    [0x1f] = 31,
    [0x20] = 32,
    [0x21] = 33,
    [0x22] = 34,
    [0x23] = 35,
    [0x24] = 36,
    [0x25] = 37,
    [0x26] = 38, /* KEY_A through KEY_L */
    [0x27] = 39, /* KEY_SEMICOLON */
    [0x28] = 40, /* KEY_APOSTROPHE */
    [0x29] = 41, /* KEY_GRAVE */
    [0x2a] = 42, /* KEY_LEFTSHIFT */
    [0x2b] = 43, /* KEY_BACKSLASH */
    [0x2c] = 44,
    [0x2d] = 45,
    [0x2e] = 46,
    [0x2f] = 47,
    [0x30] = 48,
    [0x31] = 49,
    [0x32] = 50, /* KEY_Z through KEY_M */
    [0x33] = 51, /* KEY_COMMA */
    [0x34] = 52, /* KEY_DOT */
    [0x35] = 53, /* KEY_SLASH */
    [0x36] = 54, /* KEY_RIGHTSHIFT */
    [0x37] = 55, /* KEY_KPASTERISK */
    [0x38] = 56, /* KEY_LEFTALT */
    [0x39] = 57, /* KEY_SPACE */
    [0x3a] = 58, /* KEY_CAPSLOCK */
    [0x3b] = 59,
    [0x3c] = 60,
    [0x3d] = 61,
    [0x3e] = 62,
    [0x3f] = 63,
    [0x40] = 64,
    [0x41] = 65,
    [0x42] = 66,
    [0x43] = 67,
    [0x44] = 68,
    /* KEY_F1 through KEY_F10 */
    [0x45] = 69, /* KEY_NUMLOCK */
    [0x46] = 70, /* KEY_SCROLLLOCK */
    [0x47] = 71,
    [0x48] = 72,
    [0x49] = 73, /* KEY_KP7,8,9 */
    [0x4a] = 74, /* KEY_KPMINUS */
    [0x4b] = 75,
    [0x4c] = 76,
    [0x4d] = 77, /* KEY_KP4,5,6 */
    [0x4e] = 78, /* KEY_KPPLUS */
    [0x4f] = 79,
    [0x50] = 80,
    [0x51] = 81, /* KEY_KP1,2,3 */
    [0x52] = 82, /* KEY_KP0 */
    [0x53] = 83, /* KEY_KPDOT */
    [0x57] = 87, /* KEY_F11 */
    [0x58] = 88, /* KEY_F12 */
};

/* The keys reached through the 0xE0 prefix, which is how the AT keyboard grew a
 * second bank without changing the encoding. */
static uint16_t extended_keycode(uint8_t code) {
    switch (code) {
    case 0x1c:
        return 96; /* KEY_KPENTER */
    case 0x1d:
        return 97; /* KEY_RIGHTCTRL */
    case 0x35:
        return 98; /* KEY_KPSLASH */
    case 0x37:
        return 99; /* KEY_SYSRQ */
    case 0x38:
        return 100; /* KEY_RIGHTALT */
    case 0x47:
        return 102; /* KEY_HOME */
    case 0x48:
        return 103; /* KEY_UP */
    case 0x49:
        return 104; /* KEY_PAGEUP */
    case 0x4b:
        return 105; /* KEY_LEFT */
    case 0x4d:
        return 106; /* KEY_RIGHT */
    case 0x4f:
        return 107; /* KEY_END */
    case 0x50:
        return 108; /* KEY_DOWN */
    case 0x51:
        return 109; /* KEY_PAGEDOWN */
    case 0x52:
        return 110; /* KEY_INSERT */
    case 0x53:
        return 111; /* KEY_DELETE */
    case 0x5b:
        return 125; /* KEY_LEFTMETA */
    case 0x5c:
        return 126; /* KEY_RIGHTMETA */
    case 0x5d:
        return 127; /* KEY_COMPOSE */
    default:
        return 0;
    }
}

/* --- What the two devices are -------------------------------------------- */

struct keyboard_state {
    /* Set between an 0xE0 and the byte it modifies. */
    bool extended;
};

static void keyboard_byte(struct keyboard_state *state, uint8_t byte) {
    if (byte == 0xE0U) {
        state->extended = true;
        return;
    }
    if (byte == 0xE1U)
        return; /* Pause's prefix; a key nothing here has to report. */
    bool extended = state->extended;
    state->extended = false;
    bool released = (byte & 0x80U) != 0;
    uint8_t code = (uint8_t)(byte & 0x7fU);
    uint16_t keycode =
        extended ? extended_keycode(code)
                 : (code < sizeof(set1_keymap) / sizeof(set1_keymap[0])
                        ? set1_keymap[code]
                        : 0U);
    if (keycode != 0) {
        input_emit(keyboard_id, EV_KEY, keycode, released ? 0 : 1);
        /* Every key is its own report. */
        input_emit(keyboard_id, EV_SYN, SYN_REPORT, 0);
    }
}

/* The mouse's three-byte packet: a byte of flags and two signed deltas. */
struct mouse_state {
    /* Four, though a mouse that has no wheel sends three: the fourth byte is
     * the wheel's and arrives only after the handshake in `mouse_wheel_mode`
     * has said the machine is expecting it, so both lengths are read through
     * `length` and the same decoder does both. */
    uint8_t packet[4];
    unsigned int at;
    /* Three bytes per packet, or four. */
    unsigned int length;
    /* What the buttons were last reported as. */
    uint8_t buttons;
};

static void mouse_byte(struct mouse_state *state, uint8_t byte) {
    if (state->at == 0 && (byte & 0x08U) == 0)
        return; /* Not the start of a packet; wait for one that is. */
    state->packet[state->at++] = byte;
    if (state->at != state->length)
        return;
    state->at = 0;
    const uint8_t flags = state->packet[0];
    /* Sign extension: the deltas are nine-bit, with the ninth bit sitting in
     * the flags byte, and a delta read as unsigned would make every leftward
     * movement a jump of two hundred and fifty-six. */
    int32_t x = (int32_t)state->packet[1] - ((flags & 0x10U) != 0 ? 256 : 0);
    int32_t y = (int32_t)state->packet[2] - ((flags & 0x20U) != 0 ? 256 : 0);
    if (x != 0)
        input_emit(mouse_id, EV_REL, REL_X, x);
    /* The sign, and not a detail: a PS/2 mouse counts Y upward from the bottom
     * of the screen and evdev counts it downward from the top, so the two
     * disagree about which way is positive and a pointer that did not flip here
     * would move the wrong way vertically and correctly horizontally. */
    if (y != 0)
        input_emit(mouse_id, EV_REL, REL_Y, -y);
    /* The wheel, when there is one: a signed byte of its own, and flipped for
     * the reason the Y axis is flipped and not for that reason at all. */

    int32_t wheel = 0;
    if (state->length == 4) {
        wheel = (int32_t)(int8_t)state->packet[3];
        if (wheel != 0)
            input_emit(mouse_id, EV_REL, REL_WHEEL, -wheel);
    }
    uint8_t buttons = (uint8_t)(flags & 0x07U);
    bool reported = x != 0 || y != 0 || wheel != 0;
    if (buttons != state->buttons) {
        static const uint16_t codes[3] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
        for (unsigned int index = 0; index < 3; ++index) {
            bool was = (state->buttons & (1U << index)) != 0;
            bool now = (buttons & (1U << index)) != 0;
            if (was != now)
                input_emit(mouse_id, EV_KEY, codes[index], now ? 1 : 0);
        }
        state->buttons = buttons;
        reported = true;
    }
    /* The synchronisation event ends the frame, and every packet that reported
     * anything ends with one -- a click that moved nothing included. */
    if (reported)
        input_emit(mouse_id, EV_SYN, SYN_REPORT, 0);
}

/* Everything the two decoders remember, in one place, because more than one
 * part of this file feeds them: the service loop at the bottom, and the
 * bring-up below, which reads the port while it is waiting for an
 * acknowledgement and must not drop what it reads that is not one. */
struct decoder {
    struct keyboard_state keyboard;
    struct mouse_state mouse;
};

/* Hands one byte to the device that produced it. */
static void decoder_byte(struct decoder *decoder, uint8_t status,
                         uint8_t byte) {
    if ((status & PS2_STATUS_AUX) != 0)
        mouse_byte(&decoder->mouse, byte);
    else
        keyboard_byte(&decoder->keyboard, byte);
}

/* --- Bringing the controller up ------------------------------------------- */

/* How far ahead of a command its acknowledgement may be, and how many times to
 * send a command again when the device asks for it. */
#define PS2_ACK_LOOKAHEAD 32U
#define PS2_ATTEMPTS 4U

/* What came of a command sent to a device. */
enum handshake {
    HANDSHAKE_ACK,
    HANDSHAKE_SILENT,
    HANDSHAKE_REFUSED,
};

/* The controller's own answer, as opposed to either device's. */
static bool controller_byte(struct decoder *decoder, uint8_t *value) {
    for (unsigned int seen = 0; seen < PS2_ACK_LOOKAHEAD; ++seen) {
        uint8_t status = 0;
        uint8_t byte = 0;
        if (!read_byte(&status, &byte))
            return false;
        if ((status & PS2_STATUS_AUX) == 0) {
            *value = byte;
            return true;
        }
        decoder_byte(decoder, status, byte);
    }
    return false;
}

/* Sends a command to one device and waits for that device's acknowledgement. */
static enum handshake device_command(uint8_t command, bool auxiliary,
                                     struct decoder *decoder) {
    for (unsigned int attempt = 0; attempt < PS2_ATTEMPTS; ++attempt) {
        if (auxiliary && !write_command(PS2_CMD_WRITE_AUX))
            return HANDSHAKE_SILENT;
        if (!write_data(command))
            return HANDSHAKE_SILENT;
        bool again = false;
        for (unsigned int seen = 0; seen < PS2_ACK_LOOKAHEAD; ++seen) {
            uint8_t status = 0;
            uint8_t byte = 0;
            /* Nothing at all is the one answer that means "not there", and it
             * is not worth sending the command again for. */
            if (!read_byte(&status, &byte))
                return HANDSHAKE_SILENT;
            if (((status & PS2_STATUS_AUX) != 0) == auxiliary) {
                if (byte == PS2_DEV_ACK)
                    return HANDSHAKE_ACK;
                if (byte == PS2_DEV_RESEND) {
                    again = true;
                    break;
                }
            }
            decoder_byte(decoder, status, byte);
        }
        /* The device answered, and none of what it said was an acknowledgement.
         */
        if (!again)
            return HANDSHAKE_REFUSED;
    }
    return HANDSHAKE_REFUSED;
}

/* Waits for the mouse to acknowledge the byte it has just been sent, without
 * sending anything else. */
static bool mouse_acknowledge(struct decoder *decoder) {
    for (unsigned int seen = 0; seen < PS2_ACK_LOOKAHEAD; ++seen) {
        uint8_t status = 0;
        uint8_t byte = 0;
        if (!read_byte(&status, &byte))
            return false;
        if ((status & PS2_STATUS_AUX) != 0) {
            if (byte == PS2_DEV_ACK)
                return true;
            if (byte == PS2_DEV_RESEND)
                return false;
        }
        decoder_byte(decoder, status, byte);
    }
    return false;
}

/* Waits for the mouse's acknowledgement and answers with the byte it sent after
 * it, which is how a device answers `0xF2`. */
static bool mouse_reply(struct decoder *decoder, uint8_t *value) {
    bool acknowledged = false;
    for (unsigned int seen = 0; seen < PS2_ACK_LOOKAHEAD; ++seen) {
        uint8_t status = 0;
        uint8_t byte = 0;
        if (!read_byte(&status, &byte))
            return false;
        if ((status & PS2_STATUS_AUX) != 0) {
            if (!acknowledged) {
                if (byte == PS2_DEV_ACK) {
                    acknowledged = true;
                    continue;
                }
                if (byte == PS2_DEV_RESEND)
                    return false;
            } else {
                *value = byte;
                return true;
            }
        }
        decoder_byte(decoder, status, byte);
    }
    return false;
}

/* Sends one two-byte mouse command and waits for both acknowledgements. */
static bool mouse_set_rate(uint8_t rate, struct decoder *decoder) {
    if (!write_command(PS2_CMD_WRITE_AUX) || !write_data(PS2_DEV_SET_RATE))
        return false;
    if (!mouse_acknowledge(decoder))
        return false;
    /* The prefix goes with every byte, and not only with the one that starts a
     * command: 0xD4 says the *next* byte written to the data port is the
     * mouse's, and the byte after that is the keyboard's again. */
    if (!write_command(PS2_CMD_WRITE_AUX) || !write_data(rate))
        return false;
    return mouse_acknowledge(decoder);
}

/* Puts the mouse into the protocol with a wheel in it, and answers whether it
 * went. */
static bool mouse_wheel_mode(struct decoder *decoder) {
    static const uint8_t rates[3] = {200U, 100U, 80U};
    for (size_t index = 0; index < sizeof(rates) / sizeof(rates[0]); ++index)
        if (!mouse_set_rate(rates[index], decoder))
            return false;
    if (!write_command(PS2_CMD_WRITE_AUX) || !write_data(PS2_DEV_GET_ID))
        return false;
    uint8_t identifier = 0;
    if (!mouse_reply(decoder, &identifier) || identifier != PS2_MOUSE_ID_WHEEL)
        return false;
    return mouse_set_rate(PS2_MOUSE_RATE, decoder);
}

/* Returns false for a controller that will not complete the handshake, which is
 * a machine whose ports are there but whose devices are not -- and a driver
 * that carried on regardless would poll a port that never has anything in it
 * and look exactly like a driver for hardware that works. */
static bool ps2_start(struct decoder *decoder, bool *found_keyboard,
                      bool *found_mouse, bool *found_wheel) {
    /* Both ports down first, so that nothing arrives while the configuration
     * below is being changed. */
    if (!write_command(PS2_CMD_DISABLE_FIRST) ||
        !write_command(PS2_CMD_DISABLE_AUX))
        return false;
    flush();
    if (!write_command(PS2_CMD_READ_CONFIG))
        return false;
    uint8_t config = 0;
    if (!controller_byte(decoder, &config))
        return false;
    /* Keep both interrupts masked until the bus installs the routes. */
    config =
        (uint8_t)(config & ~(PS2_CONFIG_FIRST_IRQ | PS2_CONFIG_SECOND_IRQ |
                             PS2_CONFIG_FIRST_CLOCK | PS2_CONFIG_SECOND_CLOCK));
    config = (uint8_t)(config | PS2_CONFIG_SYSTEM | PS2_CONFIG_TRANSLATE);
    if (!write_command(PS2_CMD_WRITE_CONFIG) || !write_data(config))
        return false;
    if (!write_command(PS2_CMD_ENABLE_FIRST) ||
        !write_command(PS2_CMD_ENABLE_AUX))
        return false;
    /* A mouse that will not answer is not a failure: a machine may have a
     * keyboard and no pointing device, and the keyboard is still worth having.
     */
    /* The mouse is decoded as a three-byte device unless the handshake below
     * turns it into a four-byte one, and that has to be true before the first
     * byte of a packet arrives -- which is why it is set here and not when the
     * handshake answers. */
    decoder->mouse.length = 3;
    enum handshake keyboard = device_command(PS2_DEV_ENABLE, false, decoder);
    enum handshake mouse = device_command(PS2_DEV_ENABLE, true, decoder);
    bool has_keyboard = keyboard == HANDSHAKE_ACK;
    bool has_mouse = mouse == HANDSHAKE_ACK;
    /* A mouse that does not answer the handshake is a mouse without a wheel:
     * not a failure, and not something to say out loud, because a device that
     * keeps to three bytes is working exactly as it should. */
    bool wheel = false;
    if (has_mouse && mouse_wheel_mode(decoder)) {
        decoder->mouse.length = 4;
        wheel = true;
    }
    log_text(AETHER_LOG_INFO, has_keyboard ? "ps2: keyboard scanning on\n"
                                           : "ps2: no keyboard\n");
    log_text(AETHER_LOG_INFO,
             has_mouse ? (wheel ? "ps2: mouse reporting on, with a wheel\n"
                                : "ps2: mouse reporting on\n")
                       : "ps2: no mouse\n");
    /* Said out loud only when it is the failure, because the two are machines
     * with different problems: a port that stayed silent is one with nothing
     * plugged into it, and a port that answered with something else is one
     * where the conversation went wrong and the device is probably there. */
    if (!has_mouse)
        log_text(AETHER_LOG_INFO,
                 mouse == HANDSHAKE_SILENT
                     ? "ps2: the mouse port never answered\n"
                     : "ps2: the mouse port answered, but not with an "
                       "acknowledgement\n");
    *found_keyboard = has_keyboard;
    *found_mouse = has_mouse;
    *found_wheel = wheel;
    return has_keyboard || has_mouse;
}

/* --- What the two devices are -------------------------------------------- */

/* The bus an i8042 is on, in evdev's numbering: BUS_I8042. */
#define BUS_I8042 0x11U

static void bits_set(uint32_t *bits, uint32_t index) {
    bits[index / 32U] |= 1U << (index % 32U);
}

static void text_set(char *field, size_t limit, const char *text) {
    size_t at = 0;
    while (at + 1U < limit && text[at] != '\0') {
        field[at] = text[at];
        ++at;
    }
    field[at] = '\0';
}

/* The keyboard, as it actually is. */
static void describe_keyboard(struct aether_input_device *device) {
    *device = (struct aether_input_device){0};
    text_set(device->name, sizeof(device->name),
             "AT Translated Set 2 keyboard");
    /* Where it is plugged in, in the kernel's `bus/address` spelling: the
     * i8042's first port. */
    text_set(device->phys, sizeof(device->phys), "isa0060/serio0");
    device->bustype = BUS_I8042;
    /* Three event types and no more, which is the whole of what this driver
     * reports: the key itself, and the report boundary. */
    bits_set(device->evbits, EV_SYN);
    bits_set(device->evbits, EV_KEY);
    for (uint32_t code = 0; code < 0x59U; ++code)
        if (set1_keymap[code] != 0)
            bits_set(device->keybits, set1_keymap[code]);
    static const uint8_t extended[] = {0x1c, 0x1d, 0x35, 0x37, 0x38, 0x47,
                                       0x48, 0x49, 0x4b, 0x4d, 0x4f, 0x50,
                                       0x51, 0x52, 0x53, 0x5b, 0x5c, 0x5d};
    for (size_t index = 0; index < sizeof(extended); ++index) {
        uint16_t code = extended_keycode(extended[index]);
        if (code != 0)
            bits_set(device->keybits, code);
    }
}

static void describe_mouse(struct aether_input_device *device, bool wheel) {
    *device = (struct aether_input_device){0};
    text_set(device->name, sizeof(device->name), "PS/2 Generic Mouse");
    text_set(device->phys, sizeof(device->phys), "isa0060/serio1");
    device->bustype = BUS_I8042;
    bits_set(device->evbits, EV_SYN);
    bits_set(device->evbits, EV_KEY);
    bits_set(device->evbits, EV_REL);
    bits_set(device->keybits, BTN_LEFT);
    bits_set(device->keybits, BTN_RIGHT);
    bits_set(device->keybits, BTN_MIDDLE);
    bits_set(device->relbits, REL_X);
    bits_set(device->relbits, REL_Y);
    /* The wheel is advertised only when this one has one, which is the answer
     * the bring-up got and not a claim about mice in general: a compositor
     * reads this bit to decide whether to offer scrolling at all, so a bit set
     * on a mouse that stayed in three bytes would be a control that does
     * nothing, and a bit left clear on one that did not would be a wheel that
     * reports into nothing. */
    if (wheel)
        bits_set(device->relbits, REL_WHEEL);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->ddi == 0)
        return AETHER_INVALID;
    if (!aether_io_ports_available())
        return AETHER_OK;
    /* The device is found by kind, not by address: the kernel decides where
     * the controller is and this driver only has to recognise it. */
    const struct aether_device_info *found = NULL;
    for (uint64_t ordinal = 0;; ++ordinal) {
        static struct aether_device_info info;
        int probe = ddi_resource_at(ordinal, &info);
        if (probe == AETHER_NOT_FOUND)
            break;
        if (probe)
            return probe;
        if (info.kind == AETHER_DEVICE_PS2) {
            found = &info;
            break;
        }
    }
    if (!found)
        return AETHER_NOT_FOUND;
    int64_t device = ddi_open(bootstrap->ddi, found->index);
    if (device < 0)
        return (int)device;
    /* Whether the ports may be touched at all is the kernel's decision, and
     * this is where it is asked. */
    int result = aether_device_access((aether_handle_t)device, true);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)device);
        return result;
    }
    bool has_keyboard = false;
    bool has_mouse = false;
    bool has_wheel = false;
    struct decoder decoder = {0};
    if (!ps2_start(&decoder, &has_keyboard, &has_mouse, &has_wheel)) {
        log_text(AETHER_LOG_INFO, "ps2: the controller did not answer\n");
        (void)aether_device_access((aether_handle_t)device, false);
        (void)aether_destroy_handle((aether_handle_t)device);
        return AETHER_OK;
    }
    struct aether_input_device description;
    if (has_keyboard) {
        describe_keyboard(&description);
        keyboard_id = input_add(&description);
        if (keyboard_id < 0)
            return keyboard_id;
    }
    if (has_mouse) {
        describe_mouse(&description, has_wheel);
        mouse_id = input_add(&description);
        if (mouse_id < 0)
            return mouse_id;
    }
    result = input_start(bootstrap->endpoint, "input/0");
    if (result)
        return result;
    struct device_port interrupts;
    result = device_port_open(&interrupts);
    if (result)
        return result;
    uint8_t enabled = 0;
    if (has_keyboard && !ddi_irq_route(found->index, 0, interrupts.channel, 1))
        enabled |= PS2_CONFIG_FIRST_IRQ;
    if (has_mouse && !ddi_irq_route(found->index, 1, interrupts.channel, 2))
        enabled |= PS2_CONFIG_SECOND_IRQ;
    if (enabled && (!write_command(PS2_CMD_WRITE_CONFIG) ||
                    !write_data((uint8_t)(enabled | PS2_CONFIG_SYSTEM |
                                          PS2_CONFIG_TRANSLATE))))
        enabled = 0;
    bool reported = false;
    for (;;) {
        struct device_port *service = &input_server.port;
        struct aether_queue_wait waits[] = {
            {service->queue, aether_queue_sequence(service->mapping)},
            {interrupts.queue, aether_queue_sequence(interrupts.mapping)}};
        struct aether_completion signal;
        aether_handle_t handle;
        while (!aether_queue_receive(interrupts.queue, interrupts.mapping,
                                     &signal, &handle)) {
            if (handle)
                (void)aether_destroy_handle(handle);
            if (!reported && signal.sender_program == 0) {
                log_text(AETHER_LOG_INFO, "ps2: received bus interrupt");
                reported = true;
            }
        }
        for (;;) {
            uint8_t status = aether_io_read8(PS2_STATUS);
            if (!(status & PS2_STATUS_OUTPUT))
                break;
            decoder_byte(&decoder, status, aether_io_read8(PS2_DATA));
        }
        result = device_server_poll(&input_server);
        if (result)
            return result;
        /* A periodic drain also covers missed edges and unroutable lines. */
        uint64_t delay = enabled ? UINT64_C(50000000) : UINT64_C(1000000);
        (void)aether_wait_queues(
            waits, sizeof(waits) / sizeof(*waits),
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + delay);
    }
}
