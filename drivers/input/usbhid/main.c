/* USB HID class driver: each HID interface of each usb/device entry becomes
 * evdev devices, served as "input/1". */

#include "hid.h"
#include "hidinput.h"

#include <aether/ddi.h>
#include <aether/wait-set.h>
#include <aether/boot.h>
#include <aether/input-server.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-service.h>

#define SERVICE_NAME "input/1"
#define CONTROL_TIMEOUT_MS 1000U
#define INTERRUPT_TIMEOUT_MS 60000U
#define POLL_INTERVAL UINT64_C(50000000)

#define HID_CLASS 3U
#define HID_DESCRIPTOR 0x21U
#define HID_REPORT_DESCRIPTOR 0x22U
#define HID_SET_IDLE 0x0aU
#define HID_SET_PROTOCOL 0x0bU

static void log_text(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

static void log_number(const char *text, int64_t value) {
    char line[96], digits[24];
    size_t at = strlen(text), count = 0;
    memcpy(line, text, at);
    uint64_t magnitude = value < 0 ? (uint64_t)-value : (uint64_t)value;
    do {
        digits[count++] = (char)('0' + (int)(magnitude % 10U));
        magnitude /= 10U;
    } while (magnitude != 0);
    if (value < 0)
        line[at++] = '-';
    while (count != 0)
        line[at++] = digits[--count];
    line[at++] = '\n';
    line[at] = 0;
    log_text(line);
}

/* --- USB devices ---------------------------------------------------------- */

struct hid_interface {
    struct hid_device *device;
    struct hid_descriptor *descriptor;
    struct hidin *in;
    uint8_t number, subclass, protocol, endpoint;
    uint16_t max_packet, descriptor_length;
    uint32_t report_length;
    size_t report_offset;
    int slot[HID_MAX_APPLICATIONS];
    bool running;
};

struct hid_device {
    struct hid_device *next;
    struct usb_client client;
    struct hid_interface *interfaces;
    size_t interface_count, report_bytes;
    char name[AETHER_INPUT_NAME_MAX], serial[AETHER_INPUT_UNIQ_MAX];
    uint16_t vendor, product, revision;
    bool dead;
};

static struct hid_device *devices;

static void emit(void *context, size_t device, uint16_t type, uint16_t code,
                 int32_t value) {
    struct hid_interface *interface = context;
    int slot = device < HID_MAX_APPLICATIONS ? interface->slot[device] : -1;
    if (slot >= 0)
        input_emit(slot, type, code, value);
}

struct control_wait {
    bool done;
    int status;
    uint32_t actual;
};

static void control_done(void *context, int status, uint32_t actual) {
    struct control_wait *wait = context;
    *wait =
        (struct control_wait){.done = true, .status = status, .actual = actual};
}

/* Setup is rare and short, so its control requests are synchronous. */
static int control(struct hid_device *device, uint8_t type, uint8_t request,
                   uint16_t value, uint16_t index, uint16_t length,
                   uint32_t *actual) {
    struct usb_client *client = &device->client;
    struct usb_transfer transfer = {
        .buffer = &client->buffer,
        .length = length,
        .timeout_ms = CONTROL_TIMEOUT_MS,
        .flags = USB_SHORT_OK,
        .type = USB_CONTROL,
        .setup = {type, request, value, index, length}};
    struct control_wait wait = {0};
    int result = usb_client_submit(client, &transfer, control_done, &wait);
    if (result != AETHER_OK)
        return result;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(3000000000);
    while (!wait.done) {
        result = usb_client_poll(client);
        if (wait.done)
            break;
        if (result != AETHER_OK ||
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
            /* Closing completes the request while wait is still live. */
            usb_client_close(client);
            device->dead = true;
            return result != AETHER_OK ? result : AETHER_TIMED_OUT;
        }
        (void)aether_queue_wait(client->queue, (const void *)client->mapping,
                                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                    UINT64_C(10000000));
    }
    if (actual != NULL)
        *actual = wait.actual;
    return wait.status;
}

static void string(struct hid_device *device, uint8_t index, uint16_t language,
                   char *out, size_t room) {
    out[0] = 0;
    uint32_t actual = 0;
    if (index == 0 || control(device, 0x80, USB_GET_DESCRIPTOR,
                              (uint16_t)(USB_DESC_STRING << 8 | index),
                              language, 255, &actual) != AETHER_OK)
        return;
    const uint8_t *data = (const void *)device->client.buffer.mapping;
    size_t length = actual < data[0] ? actual : data[0];
    size_t at = 0;
    for (size_t i = 2; i + 1 < length && at + 1 < room; i += 2) {
        uint16_t unit = usb_get_le16(data + i);
        out[at++] = unit >= 0x20 && unit < 0x7f ? (char)unit : '?';
    }
    while (at > 0 && out[at - 1] == ' ')
        --at;
    out[at] = 0;
}

static void hex16(char *out, uint16_t value) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 4; ++i)
        out[i] = digits[(value >> (12 - 4 * i)) & 15U];
}

static void identify(struct hid_device *device) {
    uint32_t actual = 0;
    if (control(device, 0x80, USB_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, 18,
                &actual) != AETHER_OK ||
        actual < 18)
        return;
    uint8_t identity[18];
    memcpy(identity, (const void *)device->client.buffer.mapping, 18);
    device->vendor = usb_get_le16(identity + 8);
    device->product = usb_get_le16(identity + 10);
    device->revision = usb_get_le16(identity + 12);
    uint16_t language = 0x0409;
    if ((identity[14] | identity[15] | identity[16]) != 0 &&
        control(device, 0x80, USB_GET_DESCRIPTOR, USB_DESC_STRING << 8, 0, 4,
                &actual) == AETHER_OK &&
        actual >= 4)
        language =
            usb_get_le16((const uint8_t *)device->client.buffer.mapping + 2);
    char maker[AETHER_INPUT_NAME_MAX], product[AETHER_INPUT_NAME_MAX];
    string(device, identity[14], language, maker, sizeof(maker));
    string(device, identity[15], language, product, sizeof(product));
    string(device, identity[16], language, device->serial,
           sizeof(device->serial));
    size_t at = 0, maker_length = strlen(maker);
    /* Linux's naming: "maker product", unless product already says maker. */
    bool prefixed = strlen(product) >= maker_length &&
                    memcmp(product, maker, maker_length) == 0;
    if (maker_length != 0 && !prefixed) {
        memcpy(device->name, maker, maker_length);
        at = maker_length;
        if (product[0] != 0)
            device->name[at++] = ' ';
    }
    for (size_t i = 0; product[i] != 0 && at + 1 < sizeof(device->name); ++i)
        device->name[at++] = product[i];
    device->name[at] = 0;
    if (at == 0) {
        memcpy(device->name, "HID ", 4);
        hex16(device->name + 4, device->vendor);
        device->name[8] = ':';
        hex16(device->name + 9, device->product);
        device->name[13] = 0;
    }
}

/* Finds HID interfaces, their report descriptor sizes and IN endpoints. */
static void scan_configuration(struct hid_device *device) {
    const uint8_t *data = (const void *)device->client.buffer.mapping;
    size_t length = device->client.configuration.total_length;
    struct hid_interface *current = NULL;
    for (size_t at = 0; at + 2 <= length && data[at] >= 2; at += data[at]) {
        const uint8_t *d = data + at;
        if (at + d[0] > length)
            break;
        if (d[1] == USB_DESC_INTERFACE && d[0] >= 9) {
            current = NULL;
            if (d[3] == 0 && d[5] == HID_CLASS &&
                device->interface_count <
                    device->client.configuration.interface_count) {
                current = &device->interfaces[device->interface_count++];
                *current = (struct hid_interface){.device = device,
                                                  .number = d[2],
                                                  .subclass = d[6],
                                                  .protocol = d[7]};
            }
        } else if (current != NULL && d[1] == HID_DESCRIPTOR && d[0] >= 9) {
            for (size_t i = 0; i < d[5] && 6 + i * 3 + 2 < d[0]; ++i)
                if (d[6 + i * 3] == HID_REPORT_DESCRIPTOR)
                    current->descriptor_length = usb_get_le16(d + 7 + i * 3);
        } else if (current != NULL && d[1] == USB_DESC_ENDPOINT && d[0] >= 7 &&
                   (d[3] & 3U) == USB_INTERRUPT && (d[2] & USB_DIR_IN) != 0 &&
                   current->endpoint == 0) {
            current->endpoint = d[2];
            current->max_packet = usb_get_le16(d + 4) & 0x7ffU;
        }
    }
}

static int setup_interface(struct hid_device *device,
                           struct hid_interface *interface) {
    if (interface->endpoint == 0)
        return AETHER_NOT_FOUND;
    interface->descriptor = umalloc(sizeof(*interface->descriptor));
    interface->in = ucalloc(1, sizeof(*interface->in));
    if (interface->descriptor == NULL || interface->in == NULL)
        return AETHER_NO_MEMORY;
    /* Report only on change; many devices stall this, which is fine. */
    (void)control(device, 0x21, HID_SET_IDLE, 0, interface->number, 0, NULL);
    if (device->dead)
        return AETHER_CLOSED;
    int result = AETHER_INVALID;
    uint32_t actual = 0;
    if (interface->descriptor_length != 0 &&
        interface->descriptor_length <= device->client.buffer.size) {
        result = control(device, 0x81, USB_GET_DESCRIPTOR,
                         HID_REPORT_DESCRIPTOR << 8, interface->number,
                         interface->descriptor_length, &actual);
        if (result == AETHER_OK)
            result = hid_parse((const void *)device->client.buffer.mapping,
                               actual, interface->descriptor);
    }
    if (result != AETHER_OK)
        log_number("usbhid: report descriptor unusable, status ", result);
    bool boot = interface->subclass == 1 &&
                (interface->protocol == 1 || interface->protocol == 2);
    if (result == AETHER_OK && boot)
        (void)control(device, 0x21, HID_SET_PROTOCOL, 1, interface->number, 0,
                      NULL);
    else if (result != AETHER_OK && boot) {
        /* Fall back to the boot protocol's fixed reports. */
        log_text("usbhid: using the boot protocol\n");
        result = control(device, 0x21, HID_SET_PROTOCOL, 0, interface->number,
                         0, NULL);
        if (result == AETHER_OK)
            result = interface->protocol == 1
                         ? hid_parse(hid_boot_keyboard, hid_boot_keyboard_size,
                                     interface->descriptor)
                         : hid_parse(hid_boot_mouse, hid_boot_mouse_size,
                                     interface->descriptor);
    }
    if (result != AETHER_OK || device->dead)
        return result != AETHER_OK ? result : AETHER_CLOSED;
    size_t longest = 1;
    for (size_t i = 0; i < interface->descriptor->report_count; ++i) {
        size_t bytes =
            hid_report_bytes(interface->descriptor,
                             interface->descriptor->reports[i].id, HID_INPUT);
        if (bytes > longest)
            longest = bytes;
    }
    /* All descriptor requests complete before the interrupt transfers
     * start. Pack their actual report spans into the shared DMA mapping. */
    if (longest > device->client.buffer.size - device->report_bytes)
        return AETHER_NO_SPACE;
    interface->report_offset = device->report_bytes;
    interface->report_length = (uint32_t)longest;
    device->report_bytes += longest;
    char phys[AETHER_INPUT_PHYS_MAX];
    static const char prefix[] = "usb-";
    memcpy(phys, prefix, sizeof(prefix) - 1);
    size_t at = sizeof(prefix) - 1;
    hex16(phys + at, (uint16_t)(device->client.id >> 16));
    hex16(phys + at + 4, (uint16_t)device->client.id);
    at += 8;
    memcpy(phys + at, "/input", 6);
    at += 6;
    phys[at++] = (char)('0' + interface->number % 10U);
    phys[at] = 0;
    struct hidin_identity identity = {.name = device->name,
                                      .phys = phys,
                                      .uniq = device->serial,
                                      .vendor = device->vendor,
                                      .product = device->product,
                                      .revision = device->revision};
    size_t count = hidin_setup(interface->in, interface->descriptor, &identity,
                               emit, interface);
    for (size_t i = 0; i < HID_MAX_APPLICATIONS; ++i)
        interface->slot[i] =
            i < count ? input_add(&interface->in->devices[i].description) : -1;
    return count != 0 ? AETHER_OK : AETHER_NOT_SUPPORTED;
}

static void received(void *context, int status, uint32_t actual);

static int listen(struct hid_interface *interface) {
    struct usb_client *client = &interface->device->client;
    struct usb_transfer transfer = {.buffer = &client->buffer,
                                    .offset = interface->report_offset,
                                    .length = interface->report_length,
                                    .timeout_ms = INTERRUPT_TIMEOUT_MS,
                                    .flags = USB_SHORT_OK,
                                    .endpoint = interface->endpoint,
                                    .type = USB_INTERRUPT};
    int result = usb_client_submit(client, &transfer, received, interface);
    interface->running = result == AETHER_OK;
    return result;
}

static void halt_cleared(void *context, int status, uint32_t actual) {
    (void)actual;
    struct hid_interface *interface = context;
    if (status == AETHER_OK)
        (void)listen(interface);
    else
        interface->device->dead = true;
}

static void received(void *context, int status, uint32_t actual) {
    struct hid_interface *interface = context;
    struct hid_device *device = interface->device;
    interface->running = false;
    if (status == AETHER_OK && actual != 0)
        hidin_report(interface->in,
                     (const uint8_t *)device->client.buffer.mapping +
                         interface->report_offset,
                     actual);
    if (status == AETHER_OK || status == AETHER_TIMED_OUT ||
        status == USB_TRANSACTION_ERROR || status == USB_BABBLE) {
        if (listen(interface) != AETHER_OK)
            device->dead = true;
    } else if (status == USB_STALL) {
        if (usb_client_clear_halt(&device->client, interface->endpoint,
                                  halt_cleared, interface) != AETHER_OK)
            device->dead = true;
    } else {
        device->dead = true;
    }
}

static void destroy(struct hid_device *device) {
    usb_client_close(&device->client);
    for (size_t i = 0; i < device->interface_count; ++i) {
        struct hid_interface *interface = &device->interfaces[i];
        if (interface->in != NULL && interface->descriptor != NULL &&
            interface->in->descriptor != NULL)
            hidin_release(interface->in);
        for (size_t s = 0; s < HID_MAX_APPLICATIONS; ++s)
            if (interface->slot[s] >= 0)
                input_remove(interface->slot[s]);
        ufree(interface->in);
        ufree(interface->descriptor);
    }
    ufree(device->interfaces);
    ufree(device);
}

static int open_device(void *context, const char *name,
                       aether_handle_t endpoint) {
    (void)context;
    (void)name;
    struct hid_device *device = ucalloc(1, sizeof(*device));
    if (device == NULL)
        return AETHER_NO_MEMORY;
    int result = usb_client_open(&device->client, endpoint);
    if (result != AETHER_OK) {
        ufree(device);
        return result;
    }
    size_t count = device->client.configuration.interface_count;
    if (count &&
        !(device->interfaces = ucalloc(count, sizeof(*device->interfaces)))) {
        destroy(device);
        return AETHER_NO_MEMORY;
    }
    scan_configuration(device);
    for (size_t i = 0; i < device->interface_count; ++i)
        for (size_t s = 0; s < HID_MAX_APPLICATIONS; ++s)
            device->interfaces[i].slot[s] = -1;
    if (device->interface_count == 0) {
        destroy(device);
        return AETHER_NOT_FOUND;
    }
    identify(device);
    size_t working = 0;
    for (size_t i = 0; i < device->interface_count && !device->dead; ++i)
        if (setup_interface(device, &device->interfaces[i]) == AETHER_OK)
            ++working;
    for (size_t i = 0; i < device->interface_count && !device->dead; ++i)
        if (device->interfaces[i].in != NULL &&
            device->interfaces[i].slot[0] >= 0 &&
            listen(&device->interfaces[i]) != AETHER_OK)
            device->dead = true;
    if (working == 0 || device->dead) {
        destroy(device);
        return AETHER_NOT_SUPPORTED;
    }
    log_text("usbhid: attached ");
    log_text(device->name);
    log_text("\n");
    device->next = devices;
    devices = device;
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    struct device_port *service = &input_server.port;
    struct ddi_discovery discovery;
    struct uwait_set waits = {0};
    int result = input_start(bootstrap->endpoint, SERVICE_NAME);
    if (result == AETHER_OK)
        result = ddi_subscribe(&discovery);
    if (result != AETHER_OK)
        return result;
    for (;;) {
        result = ddi_discover(&discovery, open_device, NULL);
        if (result != AETHER_OK)
            return result;
        for (struct hid_device **link = &devices; *link != NULL;) {
            struct hid_device *device = *link;
            if (!device->dead && usb_client_poll(&device->client) != AETHER_OK)
                device->dead = true;
            if (device->dead) {
                log_text("usbhid: detached ");
                log_text(device->name);
                log_text("\n");
                *link = device->next;
                destroy(device);
                continue;
            }
            link = &device->next;
        }
        result = device_server_poll(&input_server);
        if (result)
            return result;
        uwait_reset(&waits);
        if (uwait_add(&waits, service->queue, AETHER_QUEUE_WAIT_NEXT) ||
            uwait_add(&waits, discovery.notices.queue, AETHER_QUEUE_WAIT_NEXT))
            return AETHER_NO_MEMORY;
        for (struct hid_device *device = devices; device; device = device->next)
            if (uwait_add(&waits, device->client.queue, AETHER_QUEUE_WAIT_NEXT))
                return AETHER_NO_MEMORY;
        uint64_t wake =
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + POLL_INTERVAL;
        (void)uwait_until(&waits, wake);
    }
}
