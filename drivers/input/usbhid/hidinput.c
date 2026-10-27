#include "hidinput.h"

#include <aether/string.h>

#define EV_SYN 0x00U
#define EV_KEY 0x01U
#define EV_REL 0x02U
#define EV_ABS 0x03U
#define EV_MSC 0x04U
#define HIDIN_SPECIAL 0xffU
#define SYN_REPORT 0U
#define MSC_SCAN 4U

#define REL_HWHEEL 0x06U
#define REL_DIAL 0x07U
#define REL_WHEEL 0x08U
#define REL_MISC 0x09U
#define REL_WHEEL_HI_RES 0x0bU
#define REL_HWHEEL_HI_RES 0x0cU

#define ABS_X 0x00U
#define ABS_Y 0x01U
#define ABS_THROTTLE 0x06U
#define ABS_RUDDER 0x07U
#define ABS_WHEEL 0x08U
#define ABS_HAT0X 0x10U
#define ABS_HAT0Y 0x11U
#define ABS_PRESSURE 0x18U
#define ABS_TILT_X 0x1aU
#define ABS_TILT_Y 0x1bU
#define ABS_MT_SLOT 0x2fU
#define ABS_MT_TOUCH_MAJOR 0x30U
#define ABS_MT_POSITION_X 0x35U
#define ABS_MT_POSITION_Y 0x36U
#define ABS_MT_TRACKING_ID 0x39U
#define ABS_MT_PRESSURE 0x3aU

#define BTN_MISC 0x100U
#define BTN_MOUSE 0x110U
#define BTN_TRIGGER 0x120U
#define BTN_SOUTH 0x130U
#define BTN_TOOL_PEN 0x140U
#define BTN_TOOL_RUBBER 0x141U
#define BTN_TOOL_FINGER 0x145U
#define BTN_TOUCH 0x14aU
#define BTN_STYLUS 0x14bU
#define BTN_STYLUS2 0x14cU
#define BTN_TOOL_DOUBLETAP 0x14dU
#define BTN_TOOL_TRIPLETAP 0x14eU
#define BTN_TOOL_QUADTAP 0x14fU
#define BTN_DPAD_UP 0x220U
#define BTN_TRIGGER_HAPPY 0x2c0U
#define KEY_POWER 116U
#define KEY_SLEEP 142U
#define KEY_WAKEUP 143U

#define INPUT_PROP_POINTER 0U
#define INPUT_PROP_DIRECT 1U
#define INPUT_PROP_BUTTONPAD 2U
#define BUS_USB 0x03U

/* Internal codes: per-contact values and hats that are not one evdev code. */
enum {
    SPECIAL_X,
    SPECIAL_Y,
    SPECIAL_TIP,
    SPECIAL_ID,
    SPECIAL_COUNT,
    SPECIAL_PRESSURE,
    SPECIAL_MAJOR,
    SPECIAL_CONFIDENCE,
    SPECIAL_HAT
};

#define APP_POINTER HID_USAGE(HID_PAGE_DESKTOP, 0x01)
#define APP_MOUSE HID_USAGE(HID_PAGE_DESKTOP, 0x02)
#define APP_JOYSTICK HID_USAGE(HID_PAGE_DESKTOP, 0x04)
#define APP_GAMEPAD HID_USAGE(HID_PAGE_DESKTOP, 0x05)
#define APP_KEYBOARD HID_USAGE(HID_PAGE_DESKTOP, 0x06)
#define APP_KEYPAD HID_USAGE(HID_PAGE_DESKTOP, 0x07)
#define APP_MULTIAXIS HID_USAGE(HID_PAGE_DESKTOP, 0x08)
#define APP_SYSTEM HID_USAGE(HID_PAGE_DESKTOP, 0x80)
#define APP_CONSUMER HID_USAGE(HID_PAGE_CONSUMER, 0x01)
#define APP_PEN HID_USAGE(HID_PAGE_DIGITIZER, 0x02)
#define APP_TOUCHSCREEN HID_USAGE(HID_PAGE_DIGITIZER, 0x04)
#define APP_TOUCHPAD HID_USAGE(HID_PAGE_DIGITIZER, 0x05)

/* Keyboard page to evdev keycodes, as Linux's hid-input table. */
/* clang-format off */
static const uint8_t keyboard_codes[256] = {
    0, 0, 0, 0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
    50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44, 2, 3,
    4, 5, 6, 7, 8, 9, 10, 11, 28, 1, 14, 15, 57, 12, 13, 26,
    27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
    65, 66, 67, 68, 87, 88, 99, 70, 119, 110, 102, 104, 111, 107, 109, 106,
    105, 108, 103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
    72, 73, 82, 83, 86, 127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
    191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113,
    115, 114, 0, 0, 0, 121, 0, 89, 93, 124, 92, 94, 95, 0, 0, 0,
    122, 123, 90, 91, 85, 0, 0, 0, 0, 0, 0, 0, 111, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 179, 180, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 111, 0, 0, 0, 0, 0, 0, 0,
    29, 42, 56, 125, 97, 54, 100, 126, 164, 166, 165, 163, 161, 115, 114, 113,
    150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140, 0, 0, 0, 0};
/* clang-format on */

static const struct {
    uint16_t usage, code;
} consumer_codes[] = {
    {0x030, 116}, {0x040, 139}, {0x06f, 225}, {0x070, 224}, {0x0b0, 207},
    {0x0b1, 201}, {0x0b3, 208}, {0x0b4, 168}, {0x0b5, 163}, {0x0b6, 165},
    {0x0b7, 166}, {0x0b8, 161}, {0x0cd, 164}, {0x0e2, 113}, {0x0e9, 115},
    {0x0ea, 114}, {0x183, 171}, {0x18a, 155}, {0x192, 140}, {0x194, 144},
    {0x196, 150}, {0x1ae, 374}, {0x221, 217}, {0x223, 172}, {0x224, 158},
    {0x225, 159}, {0x226, 128}, {0x227, 173}, {0x22a, 156}};

static void bit_set(uint32_t *bits, uint32_t index) {
    bits[index / 32U] |= 1U << (index % 32U);
}

static struct hidin_map map_button(uint32_t application, uint32_t n) {
    uint32_t code = 0;
    if (application == APP_MOUSE || application == APP_POINTER ||
        application == APP_TOUCHPAD)
        code = n <= 8 ? BTN_MOUSE + n - 1U : n <= 18 ? BTN_MISC + n - 9U : 0;
    else if (application == APP_JOYSTICK || application == APP_MULTIAXIS)
        code = n <= 16   ? BTN_TRIGGER + n - 1U
               : n <= 56 ? BTN_TRIGGER_HAPPY + n - 17U
                         : 0;
    else if (application == APP_GAMEPAD)
        code = n <= 15   ? BTN_SOUTH + n - 1U
               : n <= 55 ? BTN_TRIGGER_HAPPY + n - 16U
                         : 0;
    else
        code = n <= 10 ? BTN_MISC + n - 1U : 0;
    return (struct hidin_map){.type = code != 0 ? EV_KEY : 0,
                              .code = (uint16_t)code};
}

static struct hidin_map
map_desktop(uint32_t application, const struct hid_field *field, uint16_t id) {
    bool relative = (field->flags & HID_RELATIVE) != 0;
    if (field->finger != 0 && (id == 0x30 || id == 0x31))
        return (struct hidin_map){HIDIN_SPECIAL,
                                  id == 0x30 ? SPECIAL_X : SPECIAL_Y};
    if (id >= 0x30 && id <= 0x35)
        return (struct hidin_map){relative ? EV_REL : EV_ABS,
                                  (uint16_t)(id - 0x30)};
    switch (id) {
    case 0x36:
        return (struct hidin_map){relative ? EV_REL : EV_ABS,
                                  relative ? REL_MISC : ABS_THROTTLE};
    case 0x37:
        return (struct hidin_map){relative ? EV_REL : EV_ABS,
                                  relative ? REL_DIAL : ABS_RUDDER};
    case 0x38:
        return (struct hidin_map){relative ? EV_REL : EV_ABS,
                                  relative ? REL_WHEEL : ABS_WHEEL};
    case 0x39:
        return (struct hidin_map){HIDIN_SPECIAL, SPECIAL_HAT};
    case 0x81:
        return (struct hidin_map){EV_KEY, KEY_POWER};
    case 0x82:
        return (struct hidin_map){EV_KEY, KEY_SLEEP};
    case 0x83:
        return (struct hidin_map){EV_KEY, KEY_WAKEUP};
    case 0x90:
    case 0x91:
    case 0x92:
    case 0x93: {
        /* Up, down, right, left; evdev orders them up, down, left, right. */
        static const uint8_t order[] = {0, 1, 3, 2};
        return (struct hidin_map){EV_KEY,
                                  (uint16_t)(BTN_DPAD_UP + order[id - 0x90])};
    }
    default:
        (void)application;
        return (struct hidin_map){0};
    }
}

static struct hidin_map map_digitizer(const struct hid_field *field,
                                      uint16_t id) {
    bool finger = field->finger != 0;
    switch (id) {
    case 0x30:
        return finger ? (struct hidin_map){HIDIN_SPECIAL, SPECIAL_PRESSURE}
                      : (struct hidin_map){EV_ABS, ABS_PRESSURE};
    case 0x32:
        return finger ? (struct hidin_map){0}
                      : (struct hidin_map){EV_KEY, BTN_TOOL_PEN};
    case 0x3d:
        return (struct hidin_map){EV_ABS, ABS_TILT_X};
    case 0x3e:
        return (struct hidin_map){EV_ABS, ABS_TILT_Y};
    case 0x42:
        return finger ? (struct hidin_map){HIDIN_SPECIAL, SPECIAL_TIP}
                      : (struct hidin_map){EV_KEY, BTN_TOUCH};
    case 0x44:
        return (struct hidin_map){EV_KEY, BTN_STYLUS};
    case 0x45:
        return (struct hidin_map){EV_KEY, BTN_TOOL_RUBBER};
    case 0x47:
        return (struct hidin_map){HIDIN_SPECIAL, SPECIAL_CONFIDENCE};
    case 0x48:
        return finger ? (struct hidin_map){HIDIN_SPECIAL, SPECIAL_MAJOR}
                      : (struct hidin_map){0};
    case 0x51:
        return (struct hidin_map){HIDIN_SPECIAL, SPECIAL_ID};
    case 0x54:
        return (struct hidin_map){HIDIN_SPECIAL, SPECIAL_COUNT};
    case 0x5a:
        return (struct hidin_map){EV_KEY, BTN_STYLUS2};
    default:
        return (struct hidin_map){0};
    }
}

static struct hidin_map
map_usage(uint32_t application, const struct hid_field *field, uint32_t usage) {
    uint16_t page = (uint16_t)(usage >> 16), id = (uint16_t)usage;
    switch (page) {
    case HID_PAGE_KEYBOARD:
        return id < 256 && keyboard_codes[id] != 0
                   ? (struct hidin_map){EV_KEY, keyboard_codes[id]}
                   : (struct hidin_map){0};
    case HID_PAGE_BUTTON:
        return id != 0 ? map_button(application, id) : (struct hidin_map){0};
    case HID_PAGE_DESKTOP:
        return map_desktop(application, field, id);
    case HID_PAGE_DIGITIZER:
        return map_digitizer(field, id);
    case HID_PAGE_CONSUMER:
        if (id == 0x238)
            return (struct hidin_map){EV_REL, REL_HWHEEL};
        for (size_t i = 0; i < sizeof(consumer_codes) / sizeof(*consumer_codes);
             ++i)
            if (consumer_codes[i].usage == id)
                return (struct hidin_map){EV_KEY, consumer_codes[i].code};
        return (struct hidin_map){0};
    default:
        return (struct hidin_map){0};
    }
}

/* Units per millimetre from a cm or inch extent, as Linux computes it. */
static int32_t resolution(const struct hid_field *field) {
    int64_t logical = (int64_t)field->logical_max - field->logical_min;
    int64_t physical = (int64_t)field->physical_max - field->physical_min;
    int exponent = field->exponent;
    if (logical <= 0 || physical <= 0)
        return 0;
    if (field->unit == 0x11)
        exponent += 1;
    else if (field->unit == 0x13)
        physical *= 254, exponent -= 1;
    else
        return 0;
    for (; exponent < 0 && logical < INT64_C(1) << 40; ++exponent)
        logical *= 10;
    for (; exponent > 0 && physical < INT64_C(1) << 40; --exponent)
        physical *= 10;
    return (int32_t)((logical + physical / 2) / physical);
}

static void set_abs(struct aether_input_device *description, uint16_t code,
                    const struct hid_field *field) {
    if (code >= AETHER_INPUT_ABS_BITS)
        return;
    bit_set(description->evbits, EV_ABS);
    bit_set(description->absbits, code);
    description->abs[code] =
        (struct aether_input_absinfo){.minimum = field->logical_min,
                                      .maximum = field->logical_max,
                                      .resolution = resolution(field)};
}

static void advertise(struct hidin_device *device,
                      const struct hid_field *field, struct hidin_map map) {
    struct aether_input_device *description = &device->description;
    switch (map.type) {
    case EV_KEY:
        if (map.code < AETHER_INPUT_KEY_BITS) {
            bit_set(description->evbits, EV_KEY);
            bit_set(description->keybits, map.code);
        }
        break;
    case EV_REL:
        bit_set(description->evbits, EV_REL);
        bit_set(description->relbits, map.code);
        if (map.code == REL_WHEEL)
            bit_set(description->relbits, REL_WHEEL_HI_RES);
        if (map.code == REL_HWHEEL)
            bit_set(description->relbits, REL_HWHEEL_HI_RES);
        break;
    case EV_ABS:
        set_abs(description, map.code, field);
        break;
    case HIDIN_SPECIAL:
        if (map.code == SPECIAL_HAT) {
            struct hid_field axis = *field;
            axis.logical_min = -1;
            axis.logical_max = 1;
            set_abs(description, ABS_HAT0X, &axis);
            set_abs(description, ABS_HAT0Y, &axis);
        } else if (map.code == SPECIAL_X || map.code == SPECIAL_Y) {
            uint16_t axis = map.code == SPECIAL_X ? ABS_X : ABS_Y;
            set_abs(description, axis, field);
            set_abs(description, (uint16_t)(ABS_MT_POSITION_X + axis), field);
        } else if (map.code == SPECIAL_PRESSURE) {
            set_abs(description, ABS_PRESSURE, field);
            set_abs(description, ABS_MT_PRESSURE, field);
        } else if (map.code == SPECIAL_MAJOR) {
            set_abs(description, ABS_MT_TOUCH_MAJOR, field);
        }
        break;
    default:
        break;
    }
}

static const char *suffix_of(uint32_t application) {
    switch (application) {
    case APP_MOUSE:
        return " Mouse";
    case APP_KEYBOARD:
        return " Keyboard";
    case APP_CONSUMER:
        return " Consumer Control";
    case APP_SYSTEM:
        return " System Control";
    case APP_TOUCHSCREEN:
        return " Touchscreen";
    case APP_TOUCHPAD:
        return " Touchpad";
    case APP_PEN:
        return " Stylus";
    default:
        return "";
    }
}

static void copy_text(char *field, size_t limit, const char *text,
                      const char *suffix) {
    size_t at = 0;
    for (; text != NULL && *text != 0 && at + 1U < limit; ++text)
        field[at++] = *text;
    for (; suffix != NULL && *suffix != 0 && at + 1U < limit; ++suffix)
        field[at++] = *suffix;
    field[at] = 0;
}

static void describe(struct hidin_device *device,
                     const struct hidin_identity *identity, bool several) {
    struct aether_input_device *description = &device->description;
    copy_text(description->name, sizeof(description->name), identity->name,
              several ? suffix_of(device->application) : NULL);
    copy_text(description->phys, sizeof(description->phys), identity->phys,
              NULL);
    copy_text(description->uniq, sizeof(description->uniq), identity->uniq,
              NULL);
    description->bustype = BUS_USB;
    description->vendor = identity->vendor;
    description->product = identity->product;
    description->revision = identity->revision;
    bit_set(description->evbits, EV_SYN);
    if (device->multitouch) {
        bit_set(description->keybits, BTN_TOUCH);
        bit_set(description->evbits, EV_KEY);
        description->abs[ABS_MT_SLOT] =
            (struct aether_input_absinfo){.maximum = HIDIN_SLOTS - 1U};
        description->abs[ABS_MT_TRACKING_ID] =
            (struct aether_input_absinfo){.maximum = 65535};
        bit_set(description->absbits, ABS_MT_SLOT);
        bit_set(description->absbits, ABS_MT_TRACKING_ID);
    }
    if (device->touchpad) {
        bit_set(description->keybits, BTN_TOOL_FINGER);
        bit_set(description->keybits, BTN_TOOL_DOUBLETAP);
        bit_set(description->keybits, BTN_TOOL_TRIPLETAP);
        bit_set(description->keybits, BTN_TOOL_QUADTAP);
        bit_set(description->propbits, INPUT_PROP_POINTER);
        if ((description->keybits[(BTN_MOUSE + 1U) / 32U] &
             (1U << ((BTN_MOUSE + 1U) % 32U))) == 0)
            bit_set(description->propbits, INPUT_PROP_BUTTONPAD);
    } else if (device->application == APP_TOUCHSCREEN) {
        bit_set(description->propbits, INPUT_PROP_DIRECT);
    } else if (device->application == APP_PEN) {
        bit_set(description->propbits, INPUT_PROP_POINTER);
    }
    if ((description->keybits[0] & ~1U) != 0 || description->keybits[1] != 0 ||
        description->keybits[2] != 0) {
        bit_set(description->evbits, EV_MSC);
        bit_set(description->mscbits, MSC_SCAN);
    }
}

size_t hidin_setup(struct hidin *in, const struct hid_descriptor *descriptor,
                   const struct hidin_identity *identity, hidin_emit emit,
                   void *context) {
    memset(in, 0, sizeof(*in));
    in->descriptor = descriptor;
    in->emit = emit;
    in->context = context;
    memset(in->device_of, 0xff, sizeof(in->device_of));
    for (size_t a = 0; a < descriptor->application_count; ++a) {
        struct hidin_device *device = &in->devices[in->device_count];
        *device =
            (struct hidin_device){.application = descriptor->applications[a]};
        bool mapped = false;
        device->multitouch = (device->application == APP_TOUCHSCREEN ||
                              device->application == APP_TOUCHPAD) &&
                             descriptor->finger_count != 0;
        device->touchpad =
            device->multitouch && device->application == APP_TOUCHPAD;
        for (size_t f = 0; f < descriptor->field_count; ++f) {
            const struct hid_field *field = &descriptor->fields[f];
            if (field->application != a || field->kind != HID_INPUT)
                continue;
            for (size_t u = 0; u < field->usage_count; ++u) {
                struct hidin_map map =
                    map_usage(device->application, field,
                              descriptor->usages[field->usage_first + u]);
                in->map[field->usage_first + u] = map;
                if (map.type != 0) {
                    advertise(device, field, map);
                    mapped |= map.type != HIDIN_SPECIAL ||
                              map.code == SPECIAL_HAT || map.code == SPECIAL_X;
                }
            }
            /* Arrays start empty, variables start at rest. */
            int32_t rest = (field->flags & HID_VARIABLE) != 0 ? 0 : -1;
            for (size_t e = 0; e < field->count; ++e)
                in->values[field->value_first + e] = rest;
        }
        if (mapped)
            in->device_of[a] = (uint8_t)in->device_count++;
    }
    for (size_t d = 0; d < in->device_count; ++d)
        describe(&in->devices[d], identity, in->device_count > 1);
    return in->device_count;
}

static void put(struct hidin *in, size_t device, uint16_t type, uint16_t code,
                int32_t value) {
    in->devices[device].dirty = true;
    in->emit(in->context, device, type, code, value);
}

static void key(struct hidin *in, size_t device, uint32_t usage,
                struct hidin_map map, int32_t value) {
    if ((usage >> 16) == HID_PAGE_KEYBOARD)
        put(in, device, EV_MSC, MSC_SCAN, (int32_t)usage);
    put(in, device, EV_KEY, map.code, value);
}

static void hat(struct hidin *in, size_t device, const struct hid_field *field,
                int32_t value, int32_t *previous) {
    static const int8_t axes[9][2] = {{0, 0}, {0, -1}, {1, -1}, {1, 0},  {1, 1},
                                      {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}};
    int32_t span = field->logical_max - field->logical_min + 1;
    int32_t index =
        value < field->logical_min || value > field->logical_max || span <= 0
            ? 0
            : (value - field->logical_min) * 8 / span + 1;
    if (index == *previous)
        return;
    int32_t old = *previous < 0 || *previous > 8 ? 0 : *previous;
    *previous = index;
    if (axes[index][0] != axes[old][0])
        put(in, device, EV_ABS, ABS_HAT0X, axes[index][0]);
    if (axes[index][1] != axes[old][1])
        put(in, device, EV_ABS, ABS_HAT0Y, axes[index][1]);
}

static void variable(struct hidin *in, size_t device,
                     const struct hid_field *field, const uint8_t *data,
                     size_t length) {
    struct hidin_device *target = &in->devices[device];
    for (size_t e = 0; e < field->count; ++e) {
        size_t u = e < field->usage_count ? e : field->usage_count - 1U;
        struct hidin_map map = in->map[field->usage_first + u];
        if (map.type == 0)
            continue;
        int32_t value = hid_value(
            field,
            hid_extract(data, length, field->offset + (uint32_t)e * field->size,
                        field->size));
        int32_t *previous = &in->values[field->value_first + e];
        if (map.type == HIDIN_SPECIAL) {
            if (map.code == SPECIAL_HAT) {
                hat(in, device, field, value, previous);
                continue;
            }
            if (map.code == SPECIAL_COUNT) {
                if (value > 0) {
                    target->expected = (uint32_t)value;
                    target->received = 0;
                }
                continue;
            }
            if (field->finger == 0 || field->finger > HIDIN_SLOTS)
                continue;
            struct hidin_contact *contact =
                &target->contacts[field->finger - 1];
            contact->seen = true;
            if (map.code == SPECIAL_X)
                contact->x = value;
            else if (map.code == SPECIAL_Y)
                contact->y = value;
            else if (map.code == SPECIAL_TIP)
                contact->tip = value != 0;
            else if (map.code == SPECIAL_ID)
                contact->id = value, contact->has_id = true;
            else if (map.code == SPECIAL_PRESSURE)
                contact->pressure = value;
            else if (map.code == SPECIAL_MAJOR)
                contact->major = value;
            else if (map.code == SPECIAL_CONFIDENCE)
                contact->confident = value != 0;
            continue;
        }
        if (map.type == EV_REL) {
            if (value == 0)
                continue;
            put(in, device, EV_REL, map.code, value);
            if (map.code == REL_WHEEL || map.code == REL_HWHEEL)
                put(in, device, EV_REL,
                    map.code == REL_WHEEL ? REL_WHEEL_HI_RES
                                          : REL_HWHEEL_HI_RES,
                    value * 120);
            continue;
        }
        if (map.type == EV_KEY)
            value = value != 0;
        if (value == *previous)
            continue;
        *previous = value;
        if (map.type == EV_KEY)
            key(in, device, hid_field_usage(in->descriptor, field, e), map,
                value);
        else
            put(in, device, map.type, map.code, value);
    }
}

static bool holds(const int32_t *values, size_t count, int32_t index) {
    for (size_t i = 0; i < count; ++i)
        if (values[i] == index)
            return true;
    return false;
}

static void array(struct hidin *in, size_t device,
                  const struct hid_field *field, const uint8_t *data,
                  size_t length) {
    int32_t now[256];
    size_t count = field->count < 256 ? field->count : 256;
    for (size_t e = 0; e < count; ++e) {
        int32_t value = hid_value(
            field,
            hid_extract(data, length, field->offset + (uint32_t)e * field->size,
                        field->size));
        int32_t index = value - field->logical_min;
        now[e] = value >= field->logical_min && value <= field->logical_max &&
                         index < (int32_t)field->usage_count
                     ? index
                     : -1;
    }
    /* All slots reporting ErrorRollOver (usage 1) means "too many keys". */
    uint32_t first =
        now[0] >= 0
            ? in->descriptor->usages[field->usage_first + (size_t)now[0]]
            : 0;
    if (first == HID_USAGE(HID_PAGE_KEYBOARD, 1))
        return;
    int32_t *previous = &in->values[field->value_first];
    for (size_t e = 0; e < count; ++e) {
        int32_t index = previous[e];
        if (index < 0 || holds(now, count, index))
            continue;
        struct hidin_map map = in->map[field->usage_first + (size_t)index];
        if (map.type == EV_KEY)
            key(in, device, in->descriptor->usages[field->usage_first + index],
                map, 0);
    }
    for (size_t e = 0; e < count; ++e) {
        int32_t index = now[e];
        if (index < 0 || holds(previous, count, index))
            continue;
        struct hidin_map map = in->map[field->usage_first + (size_t)index];
        if (map.type == EV_KEY)
            key(in, device, in->descriptor->usages[field->usage_first + index],
                map, 1);
    }
    memcpy(previous, now, count * sizeof(*now));
}

static struct hidin_slot *slot_for(struct hidin_device *device, int32_t id,
                                   bool create) {
    for (size_t s = 0; s < HIDIN_SLOTS; ++s)
        if (device->slots[s].active && device->slots[s].id == id)
            return &device->slots[s];
    if (!create)
        return NULL;
    for (size_t s = 0; s < HIDIN_SLOTS; ++s)
        if (!device->slots[s].active)
            return &device->slots[s];
    return NULL;
}

static void frame(struct hidin *in, size_t index) {
    struct hidin_device *device = &in->devices[index];
    for (size_t c = 0; c < HIDIN_SLOTS; ++c) {
        struct hidin_contact *contact = &device->contacts[c];
        if (!contact->seen)
            continue;
        ++device->received;
        int32_t id = contact->has_id ? contact->id : (int32_t)c;
        bool down = contact->tip;
        struct hidin_slot *slot = slot_for(device, id, down);
        if (slot == NULL)
            continue;
        put(in, index, EV_ABS, ABS_MT_SLOT, (int32_t)(slot - device->slots));
        if (!down) {
            slot->active = false;
            put(in, index, EV_ABS, ABS_MT_TRACKING_ID, -1);
            continue;
        }
        if (!slot->active) {
            *slot = (struct hidin_slot){
                .id = id, .tracking = in->next_tracking, .active = true};
            in->next_tracking = (in->next_tracking + 1) & 0xffff;
            put(in, index, EV_ABS, ABS_MT_TRACKING_ID, slot->tracking);
        }
        slot->x = contact->x;
        slot->y = contact->y;
        put(in, index, EV_ABS, ABS_MT_POSITION_X, contact->x);
        put(in, index, EV_ABS, ABS_MT_POSITION_Y, contact->y);
        if ((device->description.absbits[ABS_MT_PRESSURE / 32U] &
             (1U << (ABS_MT_PRESSURE % 32U))) != 0)
            put(in, index, EV_ABS, ABS_MT_PRESSURE, contact->pressure);
        if ((device->description.absbits[ABS_MT_TOUCH_MAJOR / 32U] &
             (1U << (ABS_MT_TOUCH_MAJOR % 32U))) != 0)
            put(in, index, EV_ABS, ABS_MT_TOUCH_MAJOR, contact->major);
    }
    memset(device->contacts, 0, sizeof(device->contacts));
    /* A hybrid device spreads one frame over several reports. */
    if (device->expected != 0 && device->received < device->expected)
        return;
    device->expected = device->received = 0;
    unsigned int active = 0;
    const struct hidin_slot *first = NULL;
    for (size_t s = 0; s < HIDIN_SLOTS; ++s)
        if (device->slots[s].active) {
            ++active;
            if (first == NULL)
                first = &device->slots[s];
        }
    put(in, index, EV_KEY, BTN_TOUCH, active != 0);
    if (first != NULL) {
        put(in, index, EV_ABS, ABS_X, first->x);
        put(in, index, EV_ABS, ABS_Y, first->y);
    }
    if (device->touchpad) {
        put(in, index, EV_KEY, BTN_TOOL_FINGER, active == 1);
        put(in, index, EV_KEY, BTN_TOOL_DOUBLETAP, active == 2);
        put(in, index, EV_KEY, BTN_TOOL_TRIPLETAP, active == 3);
        put(in, index, EV_KEY, BTN_TOOL_QUADTAP, active >= 4);
    }
}

void hidin_report(struct hidin *in, const uint8_t *data, size_t length) {
    const struct hid_descriptor *descriptor = in->descriptor;
    uint8_t id = 0;
    if (descriptor->numbered) {
        if (length == 0)
            return;
        id = data[0];
        ++data;
        --length;
    }
    for (size_t f = 0; f < descriptor->field_count; ++f) {
        const struct hid_field *field = &descriptor->fields[f];
        if (field->kind != HID_INPUT || field->report_id != id ||
            field->application >= HID_MAX_APPLICATIONS)
            continue;
        uint8_t device = in->device_of[field->application];
        if (device == 0xff)
            continue;
        if ((field->flags & HID_VARIABLE) != 0)
            variable(in, device, field, data, length);
        else
            array(in, device, field, data, length);
    }
    for (size_t d = 0; d < in->device_count; ++d) {
        struct hidin_device *device = &in->devices[d];
        bool contacts = false;
        for (size_t c = 0; c < HIDIN_SLOTS; ++c)
            contacts |= device->contacts[c].seen;
        if (device->multitouch && contacts)
            frame(in, d);
        if (device->dirty && (device->expected == 0 || !device->multitouch)) {
            device->dirty = false;
            in->emit(in->context, d, EV_SYN, SYN_REPORT, 0);
        }
    }
}

void hidin_release(struct hidin *in) {
    const struct hid_descriptor *descriptor = in->descriptor;
    for (size_t f = 0; f < descriptor->field_count; ++f) {
        const struct hid_field *field = &descriptor->fields[f];
        uint8_t device = field->kind == HID_INPUT &&
                                 field->application < HID_MAX_APPLICATIONS
                             ? in->device_of[field->application]
                             : 0xff;
        if (device == 0xff)
            continue;
        bool variable = (field->flags & HID_VARIABLE) != 0;
        for (size_t e = 0; e < field->count; ++e) {
            int32_t *value = &in->values[field->value_first + e];
            size_t u = variable ? e : (size_t)*value;
            if (variable ? *value != 1 : *value < 0)
                continue;
            if (u >= field->usage_count)
                u = field->usage_count - 1U;
            struct hidin_map map = in->map[field->usage_first + u];
            if (map.type == EV_KEY)
                put(in, device, EV_KEY, map.code, 0);
            *value = variable ? 0 : -1;
        }
    }
    for (size_t d = 0; d < in->device_count; ++d) {
        struct hidin_device *device = &in->devices[d];
        for (size_t s = 0; s < HIDIN_SLOTS; ++s)
            if (device->slots[s].active) {
                device->slots[s].active = false;
                put(in, d, EV_ABS, ABS_MT_SLOT, (int32_t)s);
                put(in, d, EV_ABS, ABS_MT_TRACKING_ID, -1);
            }
        if (device->dirty) {
            device->dirty = false;
            in->emit(in->context, d, EV_SYN, SYN_REPORT, 0);
        }
    }
}
