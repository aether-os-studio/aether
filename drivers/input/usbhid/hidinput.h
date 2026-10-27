#ifndef USBHID_HIDINPUT_H
#define USBHID_HIDINPUT_H

#include "hid.h"

#include <aether/input.h>

#define HIDIN_SLOTS 16U

struct hidin_map {
    uint8_t type;
    uint16_t code;
};

struct hidin_contact {
    int32_t x, y, pressure, major, id;
    bool tip, confident, seen, has_id;
};

struct hidin_slot {
    int32_t id, tracking, x, y;
    bool active;
};

/* One evdev device per application collection the driver understands. */
struct hidin_device {
    struct aether_input_device description;
    uint32_t application;
    bool multitouch, touchpad, dirty;
    struct hidin_slot slots[HIDIN_SLOTS];
    struct hidin_contact contacts[HIDIN_SLOTS];
    uint32_t expected, received;
};

typedef void (*hidin_emit)(void *context, size_t device, uint16_t type,
                           uint16_t code, int32_t value);

struct hidin {
    const struct hid_descriptor *descriptor;
    struct hidin_map map[HID_MAX_USAGES];
    int32_t values[HID_MAX_VALUES];
    struct hidin_device devices[HID_MAX_APPLICATIONS];
    uint8_t device_of[HID_MAX_APPLICATIONS];
    size_t device_count;
    int32_t next_tracking;
    hidin_emit emit;
    void *context;
};

struct hidin_identity {
    const char *name, *phys, *uniq;
    uint16_t vendor, product, revision;
};

/* Returns the number of devices, zero when nothing in it maps to evdev. */
size_t hidin_setup(struct hidin *in, const struct hid_descriptor *descriptor,
                   const struct hidin_identity *identity, hidin_emit emit,
                   void *context);
void hidin_report(struct hidin *in, const uint8_t *data, size_t length);
/* Releases everything held, as an unplug would. */
void hidin_release(struct hidin *in);

#endif
