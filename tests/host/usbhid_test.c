#include "input/usbhid/hid.h"
#include "input/usbhid/hidinput.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

struct event {
    size_t device;
    uint16_t type, code;
    int32_t value;
};

static struct event events[256];
static size_t event_count;

static void record(void *context, size_t device, uint16_t type, uint16_t code,
                   int32_t value) {
    (void)context;
    assert(event_count < sizeof(events) / sizeof(*events));
    events[event_count++] = (struct event){device, type, code, value};
}

static bool saw(uint16_t type, uint16_t code, int32_t value) {
    for (size_t i = 0; i < event_count; ++i)
        if (events[i].type == type && events[i].code == code &&
            events[i].value == value)
            return true;
    return false;
}

static bool has_bit(const uint32_t *bits, uint32_t index) {
    return (bits[index / 32U] & (1U << (index % 32U))) != 0;
}

static struct hid_descriptor descriptor;
static struct hidin in;
static const struct hidin_identity identity = {
    .name = "Test HID", .phys = "usb-0000:00:00.0-1/input0", .vendor = 0x627};

static void keyboard(void) {
    assert(hid_parse(hid_boot_keyboard, hid_boot_keyboard_size, &descriptor) ==
           AETHER_OK);
    assert(!descriptor.numbered);
    assert(hid_report_bytes(&descriptor, 0, HID_INPUT) == 8);
    assert(hid_report_bytes(&descriptor, 0, HID_OUTPUT) == 1);
    assert(hidin_setup(&in, &descriptor, &identity, record, NULL) == 1);
    const struct aether_input_device *d = &in.devices[0].description;
    assert(strcmp(d->name, "Test HID") == 0 && d->bustype == 3 &&
           d->vendor == 0x627);
    assert(has_bit(d->keybits, 30) && has_bit(d->keybits, 29) &&
           has_bit(d->keybits, 125) && has_bit(d->mscbits, 4));

    /* Left shift + a, then b added, then everything released. */
    event_count = 0;
    hidin_report(&in, (const uint8_t[]){0x02, 0, 0x04, 0, 0, 0, 0, 0}, 8);
    assert(saw(1, 42, 1) && saw(1, 30, 1) && saw(4, 4, 0x70004) &&
           events[event_count - 1].type == 0);
    event_count = 0;
    hidin_report(&in, (const uint8_t[]){0x02, 0, 0x04, 0x05, 0, 0, 0, 0}, 8);
    assert(event_count == 3 && saw(1, 48, 1));
    event_count = 0;
    /* Rollover leaves the state alone. */
    hidin_report(&in, (const uint8_t[]){0x02, 0, 1, 1, 1, 1, 1, 1}, 8);
    assert(event_count == 0);
    hidin_report(&in, (const uint8_t[]){0, 0, 0, 0, 0, 0, 0, 0}, 8);
    assert(saw(1, 42, 0) && saw(1, 30, 0) && saw(1, 48, 0));
    event_count = 0;
    hidin_report(&in, (const uint8_t[]){0, 0, 0x29, 0, 0, 0, 0, 0}, 8);
    event_count = 0;
    hidin_release(&in);
    assert(event_count == 2 && saw(1, 1, 0));
}

static const uint8_t tablet[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x35, 0x00, 0x46, 0xff, 0x7f,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0x05, 0x01, 0x09, 0x38, 0x15, 0x81,
    0x25, 0x7f, 0x35, 0x00, 0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95,
    0x01, 0x81, 0x06, 0xc0, 0xc0};

static void pointer(void) {
    assert(hid_parse(tablet, sizeof(tablet), &descriptor) == AETHER_OK);
    assert(hid_report_bytes(&descriptor, 0, HID_INPUT) == 7);
    assert(hidin_setup(&in, &descriptor, &identity, record, NULL) == 1);
    const struct aether_input_device *d = &in.devices[0].description;
    assert(has_bit(d->evbits, 3) && has_bit(d->absbits, 0) &&
           has_bit(d->absbits, 1) && d->abs[0].maximum == 0x7fff &&
           d->abs[1].minimum == 0);
    assert(has_bit(d->keybits, 0x110) && has_bit(d->keybits, 0x112));
    assert(has_bit(d->relbits, 8) && has_bit(d->relbits, 6) &&
           has_bit(d->relbits, 0x0b));
    event_count = 0;
    hidin_report(&in, (const uint8_t[]){0x01, 0x00, 0x40, 0x34, 0x12, 0xff, 1},
                 7);
    assert(saw(1, 0x110, 1) && saw(3, 0, 0x4000) && saw(3, 1, 0x1234) &&
           saw(2, 8, -1) && saw(2, 0x0b, -120) && saw(2, 6, 1));

    assert(hid_parse(hid_boot_mouse, hid_boot_mouse_size, &descriptor) ==
           AETHER_OK);
    assert(hidin_setup(&in, &descriptor, &identity, record, NULL) == 1);
    event_count = 0;
    hidin_report(&in, (const uint8_t[]){0x02, 0xfe, 0x03}, 3);
    assert(saw(1, 0x111, 1) && saw(2, 0, -2) && saw(2, 1, 3));
}

/* Two fingers, each tip/id/x/y, then a contact count, report id 4. */
static const uint8_t touch[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x04, 0x09, 0x22, 0xa1, 0x02,
    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x81, 0x03, 0x09, 0x51, 0x75, 0x08, 0x25, 0x0a, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x26, 0xff, 0x0f, 0x75, 0x10, 0x95,
    0x02, 0x55, 0x0f, 0x65, 0x11, 0x46, 0x90, 0x01, 0x81, 0x02, 0xc0, 0x05,
    0x0d, 0x09, 0x22, 0xa1, 0x02, 0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75,
    0x01, 0x95, 0x01, 0x81, 0x02, 0x75, 0x07, 0x81, 0x03, 0x09, 0x51, 0x75,
    0x08, 0x25, 0x0a, 0x81, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x26,
    0xff, 0x0f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0, 0x05, 0x0d, 0x09,
    0x54, 0x25, 0x02, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0xc0};

static void multitouch(void) {
    assert(hid_parse(touch, sizeof(touch), &descriptor) == AETHER_OK);
    assert(descriptor.numbered && descriptor.finger_count == 2);
    assert(hid_report_bytes(&descriptor, 4, HID_INPUT) == 1 + 6 + 6 + 1);
    assert(hidin_setup(&in, &descriptor, &identity, record, NULL) == 1);
    const struct aether_input_device *d = &in.devices[0].description;
    assert(has_bit(d->propbits, 1) && has_bit(d->absbits, 0x35) &&
           has_bit(d->absbits, 0x2f) && d->abs[0x35].maximum == 0xfff);
    /* 4095 units over 40 cm (400 * 10^-1 cm) is about 10 per mm. */
    assert(d->abs[0].resolution == 10);
    event_count = 0;
    hidin_report(
        &in,
        (const uint8_t[]){4, 1, 7, 0x10, 0, 0x20, 0, 1, 9, 0x30, 0, 0x40, 0, 2},
        14);
    assert(saw(3, 0x2f, 0) && saw(3, 0x39, 0) && saw(3, 0x35, 0x10) &&
           saw(3, 0x2f, 1) && saw(3, 0x39, 1) && saw(3, 0x36, 0x40) &&
           saw(1, 0x14a, 1) && saw(3, 0, 0x10));
    event_count = 0;
    hidin_report(
        &in,
        (const uint8_t[]){4, 0, 7, 0x10, 0, 0x20, 0, 1, 9, 0x31, 0, 0x40, 0, 2},
        14);
    assert(saw(3, 0x39, -1) && saw(3, 0x35, 0x31) && saw(1, 0x14a, 1));
}

int main(void) {
    keyboard();
    pointer();
    multitouch();
    puts("usbhid: ok");
    return 0;
}
