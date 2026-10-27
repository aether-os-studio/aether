#include "hid.h"

#include <aether/string.h>
#include <aether/types.h>

#define HID_STACK 4U
#define HID_COLLECTIONS 16U
#define HID_LOCAL_USAGES 512U
#define HID_FINGER HID_USAGE(HID_PAGE_DIGITIZER, 0x22)

const uint8_t hid_boot_keyboard[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29,
    0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05,
    0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03,
    0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05,
    0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xc0};
const size_t hid_boot_keyboard_size = sizeof(hid_boot_keyboard);

const uint8_t hid_boot_mouse[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05,
    0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81,
    0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0};
const size_t hid_boot_mouse_size = sizeof(hid_boot_mouse);

struct hid_global {
    uint32_t page, unit, size, count;
    int32_t logical_min, logical_max, physical_min, physical_max;
    int8_t exponent;
    uint8_t report_id;
};

struct hid_collection {
    uint8_t type, finger;
    uint32_t usage;
};

struct hid_parser {
    struct hid_global global, stack[HID_STACK];
    unsigned int depth, nesting;
    struct hid_collection collections[HID_COLLECTIONS];
    uint32_t usages[HID_LOCAL_USAGES];
    size_t usage_count;
    uint32_t usage_min;
    bool have_min;
    int application;
};

static int32_t sign_extend(uint32_t value, unsigned int bits) {
    if (bits == 0 || bits >= 32)
        return (int32_t)value;
    uint32_t sign = 1U << (bits - 1U);
    value &= (sign << 1) - 1U;
    return (int32_t)((value ^ sign) - sign);
}

uint32_t hid_extract(const uint8_t *data, size_t length, uint32_t offset,
                     uint32_t size) {
    uint32_t value = 0;
    for (uint32_t bit = 0; bit < size && bit < 32; ++bit) {
        uint32_t at = offset + bit;
        if (at / 8U >= length)
            break;
        value |= (uint32_t)((data[at / 8U] >> (at % 8U)) & 1U) << bit;
    }
    return value;
}

int32_t hid_value(const struct hid_field *field, uint32_t raw) {
    return field->logical_min < 0 ? sign_extend(raw, field->size)
                                  : (int32_t)raw;
}

uint32_t hid_field_usage(const struct hid_descriptor *descriptor,
                         const struct hid_field *field, size_t element) {
    if (field->usage_count == 0)
        return 0;
    if (element >= field->usage_count)
        element = field->usage_count - 1U;
    return descriptor->usages[field->usage_first + element];
}

static struct hid_report *report_of(struct hid_descriptor *descriptor,
                                    uint8_t id) {
    for (size_t i = 0; i < descriptor->report_count; ++i)
        if (descriptor->reports[i].id == id)
            return &descriptor->reports[i];
    if (descriptor->report_count == HID_MAX_REPORTS)
        return NULL;
    struct hid_report *report =
        &descriptor->reports[descriptor->report_count++];
    *report = (struct hid_report){.id = id};
    return report;
}

size_t hid_report_bytes(const struct hid_descriptor *descriptor, uint8_t id,
                        enum hid_report_kind kind) {
    for (size_t i = 0; i < descriptor->report_count; ++i)
        if (descriptor->reports[i].id == id)
            return (descriptor->reports[i].bits[kind] + 7U) / 8U +
                   (descriptor->numbered ? 1U : 0U);
    return 0;
}

static void add_usage(struct hid_parser *parser, uint32_t usage) {
    if (parser->usage_count < HID_LOCAL_USAGES)
        parser->usages[parser->usage_count++] = usage;
}

static uint8_t current_finger(const struct hid_parser *parser) {
    for (unsigned int i = parser->nesting; i-- > 0;)
        if (parser->collections[i].finger != 0)
            return parser->collections[i].finger;
    return 0;
}

static int main_item(struct hid_parser *parser, struct hid_descriptor *out,
                     uint8_t tag, uint32_t data) {
    const struct hid_global *global = &parser->global;
    if (tag == 0x0a) {
        if (parser->nesting == HID_COLLECTIONS)
            return AETHER_INVALID;
        uint32_t usage = parser->usage_count != 0 ? parser->usages[0] : 0;
        struct hid_collection *collection =
            &parser->collections[parser->nesting++];
        *collection =
            (struct hid_collection){.type = (uint8_t)data, .usage = usage};
        if (data == 1 && parser->application < 0) {
            if (out->application_count == HID_MAX_APPLICATIONS)
                return AETHER_LIMIT;
            parser->application = (int)out->application_count;
            out->applications[out->application_count++] = usage;
        }
        if (data == 2 && usage == HID_FINGER && out->finger_count < 255)
            collection->finger = (uint8_t)++out->finger_count;
        return AETHER_OK;
    }
    if (tag == 0x0c) {
        if (parser->nesting == 0)
            return AETHER_INVALID;
        --parser->nesting;
        bool application = true;
        for (unsigned int i = 0; i < parser->nesting; ++i)
            application &= parser->collections[i].type != 1;
        if (application)
            parser->application = -1;
        return AETHER_OK;
    }
    if (tag != 0x08 && tag != 0x09 && tag != 0x0b)
        return AETHER_OK;
    enum hid_report_kind kind = tag == 0x08   ? HID_INPUT
                                : tag == 0x09 ? HID_OUTPUT
                                              : HID_FEATURE;
    struct hid_report *report = report_of(out, global->report_id);
    if (report == NULL)
        return AETHER_LIMIT;
    uint64_t bits = (uint64_t)global->size * global->count;
    if (bits > 0x10000U)
        return AETHER_INVALID;
    uint32_t offset = report->bits[kind];
    report->bits[kind] += (uint32_t)bits;
    /* Padding, oversized blobs and items with no usage carry no events. */
    if ((data & HID_CONSTANT) != 0 || bits == 0 || global->size > 32 ||
        parser->usage_count == 0 || parser->application < 0)
        return AETHER_OK;
    if (out->field_count == HID_MAX_FIELDS ||
        out->usage_count + parser->usage_count > HID_MAX_USAGES ||
        out->value_count + global->count > HID_MAX_VALUES)
        return AETHER_LIMIT;
    struct hid_field *field = &out->fields[out->field_count++];
    *field = (struct hid_field){.report_id = global->report_id,
                                .kind = (uint8_t)kind,
                                .application = (uint8_t)parser->application,
                                .finger = current_finger(parser),
                                .flags = (uint16_t)data,
                                .size = (uint16_t)global->size,
                                .count = (uint16_t)global->count,
                                .offset = offset,
                                .logical_min = global->logical_min,
                                .logical_max = global->logical_max,
                                .physical_min = global->physical_min,
                                .physical_max = global->physical_max,
                                .unit = global->unit,
                                .exponent = global->exponent,
                                .usage_first = (uint16_t)out->usage_count,
                                .usage_count = (uint16_t)parser->usage_count,
                                .value_first = (uint16_t)out->value_count};
    memcpy(&out->usages[out->usage_count], parser->usages,
           parser->usage_count * sizeof(uint32_t));
    out->usage_count += parser->usage_count;
    out->value_count += global->count;
    return AETHER_OK;
}

static int global_item(struct hid_parser *parser, uint8_t tag, uint32_t data,
                       int32_t signed_data) {
    struct hid_global *global = &parser->global;
    switch (tag) {
    case 0x0:
        global->page = data;
        break;
    case 0x1:
        global->logical_min = signed_data;
        break;
    case 0x2:
        global->logical_max =
            global->logical_min < 0 ? signed_data : (int32_t)data;
        break;
    case 0x3:
        global->physical_min = signed_data;
        break;
    case 0x4:
        global->physical_max =
            global->physical_min < 0 ? signed_data : (int32_t)data;
        break;
    case 0x5:
        /* Usually a 4-bit two's complement nibble, sometimes a whole byte. */
        global->exponent =
            (int8_t)((data & ~0xfU) != 0 ? signed_data : sign_extend(data, 4));
        break;
    case 0x6:
        global->unit = data;
        break;
    case 0x7:
        global->size = data;
        break;
    case 0x8:
        if (data == 0 || data > 255)
            return AETHER_INVALID;
        global->report_id = (uint8_t)data;
        break;
    case 0x9:
        global->count = data;
        break;
    case 0xa:
        if (parser->depth == HID_STACK)
            return AETHER_INVALID;
        parser->stack[parser->depth++] = *global;
        break;
    case 0xb:
        if (parser->depth == 0)
            return AETHER_INVALID;
        *global = parser->stack[--parser->depth];
        break;
    default:
        break;
    }
    return AETHER_OK;
}

static void local_item(struct hid_parser *parser, uint8_t tag, uint32_t data,
                       uint8_t size) {
    /* A short usage takes the page in force when it is read. */
    if (size <= 2)
        data |= parser->global.page << 16;
    if (tag == 0x0) {
        add_usage(parser, data);
    } else if (tag == 0x1) {
        parser->usage_min = data;
        parser->have_min = true;
    } else if (tag == 0x2 && parser->have_min) {
        if (size <= 2)
            data = (parser->usage_min & 0xffff0000U) | (data & 0xffffU);
        for (uint32_t usage = parser->usage_min;
             usage <= data && parser->usage_count < HID_LOCAL_USAGES; ++usage)
            add_usage(parser, usage);
        parser->have_min = false;
    }
}

int hid_parse(const uint8_t *data, size_t length, struct hid_descriptor *out) {
    memset(out, 0, sizeof(*out));
    struct hid_parser parser = {.application = -1};
    size_t at = 0;
    while (at < length) {
        uint8_t prefix = data[at++];
        if (prefix == 0xfe) {
            /* Long items are reserved; skip their payload. */
            if (at + 2 > length)
                return AETHER_INVALID;
            at += 2U + data[at];
            continue;
        }
        uint8_t size = (uint8_t)(prefix & 3U);
        if (size == 3)
            size = 4;
        if (at + size > length)
            return AETHER_INVALID;
        uint32_t value = 0;
        for (uint8_t i = 0; i < size; ++i)
            value |= (uint32_t)data[at + i] << (8U * i);
        at += size;
        int32_t signed_value = sign_extend(value, 8U * size);
        uint8_t type = (uint8_t)((prefix >> 2) & 3U);
        uint8_t tag = (uint8_t)(prefix >> 4);
        int result = AETHER_OK;
        if (type == 0) {
            result = main_item(&parser, out, tag, value);
            parser.usage_count = 0;
            parser.have_min = false;
        } else if (type == 1) {
            if (tag == 0x8)
                out->numbered = true;
            result = global_item(&parser, tag, value, signed_value);
        } else if (type == 2) {
            local_item(&parser, tag, value, size);
        }
        if (result != AETHER_OK)
            return result;
    }
    return parser.nesting == 0 && out->field_count != 0 ? AETHER_OK
                                                        : AETHER_INVALID;
}
