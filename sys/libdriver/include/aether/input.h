#ifndef AETHER_INPUT_H
#define AETHER_INPUT_H

#include <aether/libdevice.h>

#define AETHER_INPUT_VERSION 0x494e0005U

/* The names a device answers to. */
#define AETHER_INPUT_NAME_MAX 80U
#define AETHER_INPUT_PHYS_MAX 32U
#define AETHER_INPUT_UNIQ_MAX 32U

/* How wide each capability bitmap is, in bits. */
#define AETHER_INPUT_EV_BITS 0x20U
#define AETHER_INPUT_KEY_BITS 0x300U
#define AETHER_INPUT_REL_BITS 0x10U
#define AETHER_INPUT_ABS_BITS 0x40U
#define AETHER_INPUT_SW_BITS 0x11U
#define AETHER_INPUT_MSC_BITS 0x08U
#define AETHER_INPUT_LED_BITS 0x10U
#define AETHER_INPUT_SND_BITS 0x08U
#define AETHER_INPUT_FF_BITS 0x80U
#define AETHER_INPUT_PROP_BITS 0x20U

/* A bitmap is carried in whole 32-bit words, so the count is the bits rounded
 * up: a device with 17 switch codes needs one word for 16 of them and a second
 * for the last, and a reader that walked `bits / 32` words would lose it. */
#define AETHER_INPUT_WORDS(bits) (((bits) + 31U) / 32U)

/* The event types, which are evdev's own numbers and the same ones a program
 * writes when it asks about the bits of a type. */
#define AETHER_INPUT_EV_SYN 0x00U
#define AETHER_INPUT_EV_KEY 0x01U
#define AETHER_INPUT_EV_REL 0x02U
#define AETHER_INPUT_EV_ABS 0x03U
#define AETHER_INPUT_EV_MSC 0x04U
#define AETHER_INPUT_EV_SW 0x05U
#define AETHER_INPUT_EV_LED 0x11U
#define AETHER_INPUT_EV_SND 0x12U
#define AETHER_INPUT_EV_REP 0x14U
#define AETHER_INPUT_EV_FF 0x15U

/* evdev's struct input_absinfo: one absolute axis's range. */
struct aether_input_absinfo {
    int32_t value, minimum, maximum, fuzz, flat, resolution;
};

/* What a device is, and what it can report. */
struct aether_input_device {
    char name[AETHER_INPUT_NAME_MAX];
    char phys[AETHER_INPUT_PHYS_MAX];
    char uniq[AETHER_INPUT_UNIQ_MAX];
    /* The bus the device is on and the identifiers it gave, in evdev's
     * `INPUT_DEVICE_ID` spelling. */
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint16_t revision;
    uint32_t evbits[AETHER_INPUT_WORDS(AETHER_INPUT_EV_BITS)];
    uint32_t keybits[AETHER_INPUT_WORDS(AETHER_INPUT_KEY_BITS)];
    uint32_t relbits[AETHER_INPUT_WORDS(AETHER_INPUT_REL_BITS)];
    uint32_t absbits[AETHER_INPUT_WORDS(AETHER_INPUT_ABS_BITS)];
    uint32_t swbits[AETHER_INPUT_WORDS(AETHER_INPUT_SW_BITS)];
    uint32_t mscbits[AETHER_INPUT_WORDS(AETHER_INPUT_MSC_BITS)];
    uint32_t ledbits[AETHER_INPUT_WORDS(AETHER_INPUT_LED_BITS)];
    uint32_t sndbits[AETHER_INPUT_WORDS(AETHER_INPUT_SND_BITS)];
    uint32_t ffbits[AETHER_INPUT_WORDS(AETHER_INPUT_FF_BITS)];
    /* INPUT_PROP_* bits, and the range of every axis absbits names. */
    uint32_t propbits[AETHER_INPUT_WORDS(AETHER_INPUT_PROP_BITS)];
    struct aether_input_absinfo abs[AETHER_INPUT_ABS_BITS];
    uint32_t pressed[AETHER_INPUT_WORDS(AETHER_INPUT_KEY_BITS)];
};

/* One thing that happened, in evdev's own struct: a timestamp and a
 * type/code/value triple. */
struct aether_input_event {
    int64_t seconds;
    int64_t microseconds;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

/* One aligned event record never straddles the end of the data ring. */
struct aether_input_sample {
    struct aether_input_event event;
    uint32_t device;
    uint32_t flags;
};
#define AETHER_INPUT_LOST 1U
#define AETHER_INPUT_EVENTS 1U

enum aether_input_operation {
    AETHER_INPUT_COUNT = DEVICE_FIRST_METHOD,
    AETHER_INPUT_DESCRIBE
};

int input_describe(struct device_session *session, uint32_t index,
                   struct aether_input_device *description);
#endif
