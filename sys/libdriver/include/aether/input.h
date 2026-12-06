#ifndef AETHER_INPUT_H
#define AETHER_INPUT_H

#include <aether/ipc.h>

#define AETHER_INPUT_VERSION 0x494e0003U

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

/* One conversation with the input service. */
enum aether_input_operation {
    /* How many devices there are, so that a reader can walk them. */
    AETHER_INPUT_COUNT = 1,
    /* `device` names one, and the reply carries its description as a memory
     * object the service made. */
    AETHER_INPUT_DESCRIBE,
    /* `device` names one and `length` is how many events the caller would like;
       the reply carries however many there were, as a memory object, and the
       count comes back in `length` -- zero when nothing has happened, and zero
       leaves the caller holding no memory at all rather than an empty one. */
    AETHER_INPUT_READ,
    /* `device` names one, and the reply says how many events are waiting for it
       in `length` -- without taking any of them. */
    AETHER_INPUT_PENDING
};

/* The last operation there is. */
#define AETHER_INPUT_OPERATION_MAX AETHER_INPUT_PENDING

struct aether_input_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    /* Which device the request is about. */
    uint32_t device;
    /* Out: the number of events in the reply, for a read, and the size of the
     * description, for a describe. In: how many events a read would like. */
    uint64_t length;
    uint64_t reserved[5];
};

/* The requests a program makes of an event node, and the numbers it spells them
 * with. */
#define AETHER_INPUT_IOCTL_TYPE_SHIFT 8U
#define AETHER_INPUT_IOCTL_NUMBER_SHIFT 0U
#define AETHER_INPUT_IOCTL_SIZE_SHIFT 16U
#define AETHER_INPUT_IOCTL_SIZE_MASK 0x3fffU
#define AETHER_INPUT_IOCTL_NUMBER_MASK 0xffU
#define AETHER_INPUT_IOCTL_DIRECTION_SHIFT 30U
/* The type every one of them has, which is `'E'` -- evdev's letter. */
#define AETHER_INPUT_IOCTL_TYPE 0x45U
/* What the numbers are, once the type is known to be this one. */
#define AETHER_INPUT_IOCTL_VERSION 0x01U
#define AETHER_INPUT_IOCTL_ID 0x02U
#define AETHER_INPUT_IOCTL_REPEAT 0x03U
#define AETHER_INPUT_IOCTL_KEYCODE 0x04U
#define AETHER_INPUT_IOCTL_NAME 0x06U
#define AETHER_INPUT_IOCTL_PHYS 0x07U
#define AETHER_INPUT_IOCTL_UNIQ 0x08U
#define AETHER_INPUT_IOCTL_PROPERTIES 0x09U
#define AETHER_INPUT_IOCTL_MT_SLOTS 0x0aU
/* The state of what a device controls rather than what it reports: which keys
 * are down, which lights are on, which switches are closed. */
#define AETHER_INPUT_IOCTL_KEY_STATE 0x18U
#define AETHER_INPUT_IOCTL_LED_STATE 0x19U
#define AETHER_INPUT_IOCTL_SND_STATE 0x1aU
#define AETHER_INPUT_IOCTL_SW_STATE 0x1bU
/* `EVIOCGBIT(event_type, length)` is this plus the type: zero asks which event
 * types the device has at all, and any other asks which codes of that type it
 * can report. */
#define AETHER_INPUT_IOCTL_BIT_BASE 0x20U
#define AETHER_INPUT_IOCTL_TYPE_LIMIT 0x20U
/* `EVIOCGABS(axis)`, one per axis of an absolute device. */
#define AETHER_INPUT_IOCTL_ABS_BASE 0x40U
#define AETHER_INPUT_IOCTL_ABS_LIMIT 0x80U
/* `EVIOCSFF` and the rest of the force-feedback range, which is a device
 * being told something rather than asked. */
#define AETHER_INPUT_IOCTL_FF_BASE 0x80U
/* The version evdev's own protocol is at, which is what `EVIOCGVERSION`
 * answers. */
#define AETHER_INPUT_IOCTL_EVDEV_VERSION 0x010001
/* EVIOCREVOKE takes a zero by value even though it uses _IOW. */
#define AETHER_INPUT_IOCTL_REVOKE 0x40044591U

int aether_input_request(aether_handle_t endpoint, aether_handle_t reply,
                         uint32_t operation, uint32_t device, uint64_t length,
                         uint64_t cookie);
int aether_input_decode(const struct aether_completion *completion,
                        struct aether_input_control *control);

#endif
