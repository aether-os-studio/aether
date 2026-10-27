#ifndef USBHID_HID_H
#define USBHID_HID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HID_MAX_FIELDS 128U
#define HID_MAX_USAGES 2048U
#define HID_MAX_APPLICATIONS 8U
#define HID_MAX_REPORTS 32U
#define HID_MAX_VALUES 1024U

/* Main item flags, as the descriptor spells them. */
#define HID_CONSTANT 0x01U
#define HID_VARIABLE 0x02U
#define HID_RELATIVE 0x04U
#define HID_NULL_STATE 0x40U

enum hid_report_kind { HID_INPUT, HID_OUTPUT, HID_FEATURE };

/* Usage pages this driver maps. */
#define HID_PAGE_DESKTOP 0x01U
#define HID_PAGE_KEYBOARD 0x07U
#define HID_PAGE_LED 0x08U
#define HID_PAGE_BUTTON 0x09U
#define HID_PAGE_CONSUMER 0x0cU
#define HID_PAGE_DIGITIZER 0x0dU
#define HID_USAGE(page, id) (((uint32_t)(page) << 16) | (uint32_t)(id))

/* One main item: count elements of size bits, from offset in its report. */
struct hid_field {
    uint8_t report_id, kind, application, finger;
    uint16_t flags;
    uint16_t size, count;
    uint32_t offset;
    int32_t logical_min, logical_max, physical_min, physical_max;
    uint32_t unit;
    int8_t exponent;
    /* Variable: one usage per element. Array: the usages values index. */
    uint16_t usage_first, usage_count;
    uint16_t value_first;
};

struct hid_report {
    uint8_t id;
    uint32_t bits[3];
};

struct hid_descriptor {
    struct hid_field fields[HID_MAX_FIELDS];
    uint32_t usages[HID_MAX_USAGES];
    uint32_t applications[HID_MAX_APPLICATIONS];
    struct hid_report reports[HID_MAX_REPORTS];
    size_t field_count, usage_count, application_count, report_count;
    size_t value_count, finger_count;
    bool numbered;
};

int hid_parse(const uint8_t *data, size_t length, struct hid_descriptor *out);
/* The bytes a report of this id and kind takes, its id byte included. */
size_t hid_report_bytes(const struct hid_descriptor *descriptor, uint8_t id,
                        enum hid_report_kind kind);
uint32_t hid_extract(const uint8_t *data, size_t length, uint32_t offset,
                     uint32_t size);
int32_t hid_value(const struct hid_field *field, uint32_t raw);
uint32_t hid_field_usage(const struct hid_descriptor *descriptor,
                         const struct hid_field *field, size_t element);

/* The fixed boot protocol layouts, for devices with no usable descriptor. */
extern const uint8_t hid_boot_keyboard[];
extern const size_t hid_boot_keyboard_size;
extern const uint8_t hid_boot_mouse[];
extern const size_t hid_boot_mouse_size;

#endif
