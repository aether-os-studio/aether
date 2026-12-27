/* USB HID class driver: each HID interface of each usb/device entry becomes
 * evdev devices, served as "input/1". */

#include "hid.h"
#include "hidinput.h"

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/input.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-service.h>

#define SERVICE_NAME "input/1"
#define INPUT_DEVICE_LIMIT 16U
#define INPUT_EVENT_LIMIT 256U
#define INPUT_QUEUE_CAPACITY 16U
#define INPUT_REPLY_BYTES 8192U
#define INPUT_RIGHTS                                                           \
    (AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_DUPLICATE |           \
     AETHER_RIGHT_TRANSFER)
#define INTERFACE_LIMIT 8U
#define REPORT_LIMIT 1024U
#define REPORT_BASE 4096U
#define CONTROL_TIMEOUT_MS 1000U
#define INTERRUPT_TIMEOUT_MS 60000U
#define IGNORED_LIMIT 64U
#define WAIT_LIMIT 24U
#define POLL_INTERVAL UINT64_C(50000000)

#define HID_CLASS 3U
#define HID_DESCRIPTOR 0x21U
#define HID_REPORT_DESCRIPTOR 0x22U
#define HID_SET_IDLE 0x0aU
#define HID_SET_PROTOCOL 0x0bU

_Static_assert(sizeof(struct aether_input_device) <= INPUT_REPLY_BYTES,
               "a device description outgrew its reply");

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

/* --- The input service ---------------------------------------------------- */

struct input_ring {
    struct aether_input_event events[INPUT_EVENT_LIMIT];
    unsigned int head, tail;
    bool lost;
};

/* Slots outlive devices so a replugged keyboard keeps its event node. */
struct input_slot {
    struct aether_input_device description;
    struct input_ring ring;
    bool attached;
};

static struct input_slot slots[INPUT_DEVICE_LIMIT];
static uint32_t slot_count;

static void ring_put(struct input_ring *ring, uint16_t type, uint16_t code,
                     int32_t value) {
    unsigned int next = (ring->head + 1U) % INPUT_EVENT_LIMIT;
    if (next == ring->tail) {
        ring->tail = (ring->tail + 1U) % INPUT_EVENT_LIMIT;
        ring->lost = true;
    }
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    ring->events[ring->head] = (struct aether_input_event){
        .seconds = now / INT64_C(1000000000),
        .microseconds = (now % INT64_C(1000000000)) / 1000,
        .type = type,
        .code = code,
        .value = value};
    ring->head = next;
}

static uint64_t ring_count(const struct input_ring *ring) {
    return (ring->head + INPUT_EVENT_LIMIT - ring->tail) % INPUT_EVENT_LIMIT;
}

static bool same_device(const struct aether_input_device *a,
                        const struct aether_input_device *b) {
    return a->vendor == b->vendor && a->product == b->product &&
           memcmp(a->name, b->name, sizeof(a->name)) == 0 &&
           memcmp(a->phys, b->phys, sizeof(a->phys)) == 0;
}

static int slot_attach(const struct aether_input_device *description) {
    for (uint32_t i = 0; i < slot_count; ++i)
        if (!slots[i].attached &&
            same_device(&slots[i].description, description)) {
            slots[i].attached = true;
            return (int)i;
        }
    if (slot_count == INPUT_DEVICE_LIMIT)
        return -1;
    struct input_slot *slot = &slots[slot_count];
    memset(slot, 0, sizeof(*slot));
    slot->description = *description;
    slot->attached = true;
    return (int)slot_count++;
}

static int reply_memory(aether_handle_t *handle, void **window) {
    int64_t memory = aether_memory_create(INPUT_REPLY_BYTES,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, INPUT_REPLY_BYTES,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return (int)address;
    }
    *handle = (aether_handle_t)memory;
    *window = (void *)(uintptr_t)address;
    return AETHER_OK;
}

static void answer(struct aether_message *response,
                   const struct aether_input_control *request) {
    struct aether_input_control control = *request;
    control.status = AETHER_NOT_SUPPORTED;
    control.length = 0;
    *response = (struct aether_message){0};
    bool clean = request->version == AETHER_INPUT_VERSION;
    for (size_t i = 0; i < 5 && clean; ++i)
        clean = request->reserved[i] == 0;
    struct input_slot *slot =
        clean && request->device < slot_count ? &slots[request->device] : NULL;
    if (clean && request->operation == AETHER_INPUT_COUNT) {
        control.status = AETHER_OK;
        control.length = slot_count;
    } else if (slot != NULL && request->operation == AETHER_INPUT_DESCRIBE) {
        aether_handle_t handle;
        void *window;
        control.status = reply_memory(&handle, &window);
        if (control.status == AETHER_OK) {
            memcpy(window, &slot->description, sizeof(slot->description));
            (void)aether_unmap(0, (uint64_t)(uintptr_t)window,
                               INPUT_REPLY_BYTES);
            control.length = sizeof(slot->description);
            response->capability = handle;
            response->length = sizeof(slot->description);
            response->rights = INPUT_RIGHTS;
        }
    } else if (slot != NULL && request->operation == AETHER_INPUT_PENDING) {
        control.status = AETHER_OK;
        control.length = ring_count(&slot->ring) + (slot->ring.lost ? 1U : 0U);
    } else if (slot != NULL && request->operation == AETHER_INPUT_READ) {
        struct input_ring *ring = &slot->ring;
        uint64_t limit = INPUT_REPLY_BYTES / sizeof(struct aether_input_event);
        uint64_t waiting = ring_count(ring) + (ring->lost ? 1U : 0U);
        if (waiting > request->length)
            waiting = request->length;
        if (waiting > limit)
            waiting = limit;
        control.status = AETHER_OK;
        aether_handle_t handle;
        void *window;
        if (waiting != 0)
            control.status = reply_memory(&handle, &window);
        if (waiting != 0 && control.status == AETHER_OK) {
            struct aether_input_event *out = window;
            uint64_t at = 0;
            if (ring->lost) {
                int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
                out[at++] = (struct aether_input_event){
                    .seconds = now / INT64_C(1000000000),
                    .microseconds = (now % INT64_C(1000000000)) / 1000,
                    .type = 0,
                    .code = 3};
                ring->lost = false;
            }
            for (; at < waiting; ++at) {
                out[at] = ring->events[ring->tail];
                ring->tail = (ring->tail + 1U) % INPUT_EVENT_LIMIT;
            }
            (void)aether_unmap(0, (uint64_t)(uintptr_t)window,
                               INPUT_REPLY_BYTES);
            control.length = at;
            response->capability = handle;
            response->length = at * sizeof(struct aether_input_event);
            response->rights = INPUT_RIGHTS;
        }
    }
    response->control_length = sizeof(control);
    memcpy(response->control, &control, sizeof(control));
}

struct service {
    aether_handle_t queue, channel, recipient;
    uintptr_t mapping;
    struct aether_message response;
    int64_t reply_deadline;
    bool registered;
};

static void serve(struct service *service, aether_handle_t bus) {
    if (!service->registered) {
        int result = ambus_register(bus, service->channel, SERVICE_NAME, 1);
        service->registered = result == AETHER_OK;
    }
    for (unsigned int budget = 0; budget < 32; ++budget) {
        if (service->recipient != 0) {
            int sent =
                aether_channel_send(service->recipient, &service->response);
            if (sent == AETHER_BUSY &&
                aether_clock(AETHER_CLOCK_MONOTONIC) < service->reply_deadline)
                return;
            if (sent != AETHER_OK && service->response.capability != 0)
                (void)aether_destroy_handle(service->response.capability);
            (void)aether_destroy_handle(service->recipient);
            service->recipient = 0;
        }
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int result =
            aether_queue_receive(service->queue, (const void *)service->mapping,
                                 &completion, &capability);
        if (result != AETHER_OK)
            return;
        struct ambus_control control;
        if (capability == 0 && ambus_decode(&completion, &control) == AETHER_OK)
            continue;
        if (capability != 0 && completion.flags == AETHER_COMPLETION_CHANNEL &&
            completion.control_length == sizeof(struct aether_input_control)) {
            struct aether_input_control request;
            memcpy(&request, completion.control, sizeof(request));
            answer(&service->response, &request);
            service->response.cookie = completion.cookie;
            service->recipient = capability;
            service->reply_deadline =
                aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
            continue;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
}

/* --- USB devices ---------------------------------------------------------- */

struct hid_interface {
    struct hid_device *device;
    struct hid_descriptor *descriptor;
    struct hidin *in;
    uint8_t number, subclass, protocol, endpoint;
    uint16_t max_packet, descriptor_length;
    uint32_t report_length;
    int slot[HID_MAX_APPLICATIONS];
    bool running;
};

struct hid_device {
    struct hid_device *next;
    char source[AMBUS_NAME_SIZE];
    struct usb_client client;
    struct hid_interface interfaces[INTERFACE_LIMIT];
    size_t interface_count;
    char name[AETHER_INPUT_NAME_MAX], serial[AETHER_INPUT_UNIQ_MAX];
    uint16_t vendor, product, revision;
    bool dead;
};

static struct hid_device *devices;
static char ignored[IGNORED_LIMIT][AMBUS_NAME_SIZE];
static size_t ignored_count;

static void emit(void *context, size_t device, uint16_t type, uint16_t code,
                 int32_t value) {
    struct hid_interface *interface = context;
    int slot = device < HID_MAX_APPLICATIONS ? interface->slot[device] : -1;
    if (slot >= 0)
        ring_put(&slots[slot].ring, type, code, value);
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
                device->interface_count < INTERFACE_LIMIT) {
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
    interface->in = umalloc(sizeof(*interface->in));
    if (interface->descriptor == NULL || interface->in == NULL)
        return AETHER_NO_MEMORY;
    /* Report only on change; many devices stall this, which is fine. */
    (void)control(device, 0x21, HID_SET_IDLE, 0, interface->number, 0, NULL);
    if (device->dead)
        return AETHER_CLOSED;
    int result = AETHER_INVALID;
    uint32_t actual = 0;
    if (interface->descriptor_length != 0 &&
        interface->descriptor_length <= REPORT_BASE) {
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
    interface->report_length =
        (uint32_t)(longest < REPORT_LIMIT ? longest : REPORT_LIMIT);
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
            i < count ? slot_attach(&interface->in->devices[i].description)
                      : -1;
    return count != 0 ? AETHER_OK : AETHER_NOT_SUPPORTED;
}

static void received(void *context, int status, uint32_t actual);

static int listen(struct hid_interface *interface, size_t ordinal) {
    struct usb_client *client = &interface->device->client;
    struct usb_transfer transfer = {.buffer = &client->buffer,
                                    .offset =
                                        REPORT_BASE + ordinal * REPORT_LIMIT,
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
        (void)listen(interface,
                     (size_t)(interface - interface->device->interfaces));
    else
        interface->device->dead = true;
}

static void received(void *context, int status, uint32_t actual) {
    struct hid_interface *interface = context;
    struct hid_device *device = interface->device;
    size_t ordinal = (size_t)(interface - device->interfaces);
    interface->running = false;
    if (status == AETHER_OK && actual != 0)
        hidin_report(interface->in,
                     (const uint8_t *)device->client.buffer.mapping +
                         REPORT_BASE + ordinal * REPORT_LIMIT,
                     actual);
    if (status == AETHER_OK || status == AETHER_TIMED_OUT ||
        status == USB_TRANSACTION_ERROR || status == USB_BABBLE) {
        if (listen(interface, ordinal) != AETHER_OK)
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
                slots[interface->slot[s]].attached = false;
        ufree(interface->in);
        ufree(interface->descriptor);
    }
    ufree(device);
}

static void ignore(const char *name) {
    if (ignored_count < IGNORED_LIMIT)
        memcpy(ignored[ignored_count++], name, AMBUS_NAME_SIZE);
}

/* AETHER_BUSY means another driver holds it now; it is retried later. */
static int open_device(const char *name, aether_handle_t endpoint) {
    struct hid_device *device = ucalloc(1, sizeof(*device));
    if (device == NULL)
        return AETHER_NO_MEMORY;
    int result = usb_client_open(&device->client, endpoint);
    if (result != AETHER_OK) {
        ufree(device);
        return result;
    }
    memcpy(device->source, name, AMBUS_NAME_SIZE);
    scan_configuration(device);
    for (size_t i = 0; i < INTERFACE_LIMIT; ++i)
        for (size_t s = 0; s < HID_MAX_APPLICATIONS; ++s)
            device->interfaces[i].slot[s] = -1;
    if (device->interface_count == 0) {
        ignore(name);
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
            listen(&device->interfaces[i], i) != AETHER_OK)
            device->dead = true;
    if (working == 0 || device->dead) {
        if (!device->dead)
            ignore(name);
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

struct discovery {
    aether_handle_t queue, reply, bus;
    uintptr_t mapping;
    uint64_t cookie;
    char cursor[AMBUS_NAME_SIZE];
    int64_t retry_at, deadline;
    bool pending;
};

static bool known(const char *name) {
    for (struct hid_device *device = devices; device != NULL;
         device = device->next)
        if (memcmp(device->source, name, AMBUS_NAME_SIZE) == 0)
            return true;
    for (size_t i = 0; i < ignored_count; ++i)
        if (memcmp(ignored[i], name, AMBUS_NAME_SIZE) == 0)
            return true;
    return false;
}

static int discover(struct discovery *discovery, int64_t now) {
    if (!discovery->pending && now >= discovery->retry_at) {
        ++discovery->cookie;
        int result =
            ambus_enumerate(discovery->bus, discovery->reply, "usb/device/",
                            discovery->cursor, discovery->cookie);
        discovery->pending = result == AETHER_OK;
        discovery->deadline = now + INT64_C(1000000000);
        discovery->retry_at = now + INT64_C(100000000);
    }
    struct aether_completion completion;
    aether_handle_t capability = 0;
    int result = aether_queue_receive(
        discovery->queue, (void *)discovery->mapping, &completion, &capability);
    if (result == AETHER_BUSY) {
        if (now >= discovery->deadline)
            discovery->pending = false;
        return AETHER_OK;
    }
    if (result != AETHER_OK)
        return result;
    struct ambus_control control;
    if (completion.cookie == discovery->cookie &&
        ambus_decode(&completion, &control) == AETHER_OK &&
        control.operation == AMBUS_ENUMERATE) {
        discovery->pending = false;
        if (control.status == AETHER_OK && capability != 0 &&
            completion.flags == AETHER_COMPLETION_CHANNEL) {
            /* The client talks over the capability but does not keep it. */
            if (!known(control.name))
                result = open_device(control.name, capability);
            if (result != AETHER_NO_MEMORY)
                memcpy(discovery->cursor, control.name, AMBUS_NAME_SIZE);
            discovery->retry_at = now;
        } else if (control.status == AETHER_NOT_FOUND) {
            discovery->cursor[0] = 0;
            discovery->retry_at = now + INT64_C(1000000000);
        }
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return AETHER_OK;
}

static int queue_open(aether_handle_t *queue, uintptr_t *mapping,
                      aether_handle_t *channel, uint32_t capacity) {
    int64_t handle = aether_queue_create(capacity);
    if (handle < 0)
        return (int)handle;
    *queue = (aether_handle_t)handle;
    handle = aether_queue_map(*queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    *mapping = (uintptr_t)handle;
    handle = aether_channel_create(*queue);
    if (handle < 0)
        return (int)handle;
    *channel = (aether_handle_t)handle;
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    struct service service = {0};
    struct discovery discovery = {.bus = bootstrap->endpoint};
    int result = queue_open(&service.queue, &service.mapping, &service.channel,
                            INPUT_QUEUE_CAPACITY);
    if (result == AETHER_OK)
        result = queue_open(&discovery.queue, &discovery.mapping,
                            &discovery.reply, 8);
    if (result != AETHER_OK)
        return result;
    for (;;) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        result = discover(&discovery, now);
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
        serve(&service, bootstrap->endpoint);
        struct aether_queue_wait waits[WAIT_LIMIT];
        size_t live = 0;
        waits[live++] = (struct aether_queue_wait){
            service.queue,
            aether_queue_sequence((const void *)service.mapping)};
        waits[live++] = (struct aether_queue_wait){
            discovery.queue,
            aether_queue_sequence((const void *)discovery.mapping)};
        for (struct hid_device *device = devices;
             device != NULL && live < WAIT_LIMIT; device = device->next)
            waits[live++] = (struct aether_queue_wait){
                device->client.queue,
                aether_queue_sequence((const void *)device->client.mapping)};
        uint64_t wake =
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
            (service.recipient != 0 || !service.registered ? UINT64_C(1000000)
                                                           : POLL_INTERVAL);
        (void)aether_wait_queues(waits, live, wake);
    }
}
