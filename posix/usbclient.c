#include "usbclient.h"
#include "hotplug.h"
#include <aether/ambus.h>
#include <aether/format.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/usb-protocol.h>

#define PREFIX "usb/device/"
#define SECOND UINT64_C(1000000000)

struct device {
    struct device *next;
    char name[AMBUS_NAME_SIZE];
    bool seen;
    size_t count;
    struct posix_usb_interface {
        struct hotplug_device *node;
        char alias[POSIX_USB_ALIAS_SIZE];
    } *interfaces;
};

static struct device *devices, *pending;
static struct ulock devices_lock;
static size_t ordinal;
static aether_handle_t queue, reply, endpoint;
static const struct aether_queue_header *mapping;
static uint64_t cookie, deadline, next_scan;
static char cursor[AMBUS_NAME_SIZE];
static bool watching, dirty = true;
static enum { IDLE, ENUMERATE, DESCRIBE } phase;

static bool open_queue(void) {
    int64_t q = aether_queue_create(USB_PROTOCOL_DEPTH);
    if (q < 0)
        return false;
    int64_t p = aether_queue_map((aether_handle_t)q, 0, 0);
    if (p >= 0) {
        mapping = (void *)(uintptr_t)p;
        int64_t ch = aether_channel_create((aether_handle_t)q);
        if (ch >= 0) {
            queue = (aether_handle_t)q;
            reply = (aether_handle_t)ch;
            return true;
        }
        (void)aether_unmap(0, (uintptr_t)p, mapping->mapping_size);
        mapping = NULL;
    }
    (void)aether_destroy_handle((aether_handle_t)q);
    return false;
}

bool posix_usbclient_observe(struct aether_queue_wait *wait) {
    if (!mapping)
        return false;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(mapping)};
    return true;
}

static void release(struct device *d) {
    for (size_t i = 0; i < d->count; ++i)
        if (d->interfaces[i].node)
            posix_hotplug_remove(d->interfaces[i].node);
    ufree(d->interfaces);
    ufree(d);
}

static void finish_device(void) {
    if (endpoint) {
        (void)aether_destroy_handle(endpoint);
        endpoint = 0;
    }
    if (pending) {
        release(pending);
        pending = NULL;
    }
}

static void request(aether_handle_t bus, uint64_t now) {
    ++cookie;
    int result;
    if (pending) {
        struct usb_control c = {.version = USB_PROTOCOL_VERSION,
                                .operation = USB_DESCRIBE,
                                .offset = ordinal};
        phase = DESCRIBE;
        result = usb_send(endpoint, &c, reply, AETHER_RIGHT_WRITE, cookie);
    } else {
        phase = ENUMERATE;
        result = ambus_enumerate(bus, reply, PREFIX, cursor, cookie);
    }
    deadline = now + 2 * SECOND;
    if (result != AETHER_OK) {
        finish_device();
        phase = IDLE;
        next_scan = now + SECOND;
    }
}

/* Only accept the two fixed-width hex components produced by the USB bus.
 * The resulting interface name is also safe in a sysfs path and a unit name. */
static bool valid_endpoint(const char *s) {
    size_t prefix = sizeof(PREFIX) - 1;
    if (strnlen(s, AMBUS_NAME_SIZE) != prefix + 33 || memcmp(s, PREFIX, prefix))
        return false;
    for (size_t i = 0; i < 33; ++i) {
        char ch = s[prefix + i];
        if (i == 16 ? ch != '/'
                    : !((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
            return false;
    }
    return true;
}

static struct hotplug_device *publish(const char *endpoint_name,
                                      const struct usb_match_info *id,
                                      char alias[POSIX_USB_ALIAS_SIZE]) {
    char name[AMBUS_NAME_SIZE + 8], number[3], properties[128];
    const char *suffix = endpoint_name + sizeof(PREFIX) - 1;
    usnprintf(name, sizeof(name), "usb%.16s.%s.%02x", suffix, suffix + 17,
              id->number);
    usnprintf(number, sizeof(number), "%02x", id->number);
    usnprintf(alias, POSIX_USB_ALIAS_SIZE,
              "usb:v%04Xp%04Xd%04Xdc%02Xdsc%02Xdp%02Xic%02Xisc%02Xip%02Xin%02X",
              id->vendor, id->product, id->revision, id->device_class,
              id->device_subclass, id->device_protocol, id->interface_class,
              id->interface_subclass, id->interface_protocol, id->number);
    usnprintf(properties, sizeof(properties),
              "DEVTYPE=usb_interface\nMODALIAS=%s\n", alias);
    const struct hotplug_attribute attrs[] = {
        {.name = "modalias", .value = alias},
        {.name = "aether_endpoint", .value = endpoint_name},
        {.name = "bInterfaceNumber", .value = number}};
    return posix_hotplug_add("usb", name, properties, attrs,
                             sizeof(attrs) / sizeof(*attrs));
}

static void described(const struct usb_control *c) {
    if (c->status != AETHER_OK || c->actual == 0 || c->actual > UINT8_MAX)
        goto failed;
    if (ordinal == 0) {
        pending->interfaces = ucalloc(c->actual, sizeof(*pending->interfaces));
        if (!pending->interfaces)
            goto failed;
        pending->count = c->actual;
    }
    if (c->actual != pending->count)
        goto failed;
    struct posix_usb_interface *iface = &pending->interfaces[ordinal];
    iface->node = publish(pending->name, &c->identity, iface->alias);
    if (!iface->node)
        goto failed;
    if (++ordinal < pending->count)
        return;
    pending->seen = true;
    ulock_lock(&devices_lock);
    pending->next = devices;
    devices = pending;
    ulock_unlock(&devices_lock);
    pending = NULL;
failed:
    finish_device();
}

static void scan_finished(void) {
    struct device *gone = NULL;
    ulock_lock(&devices_lock);
    for (struct device **it = &devices; *it;) {
        struct device *d = *it;
        if (d->seen) {
            it = &d->next;
        } else {
            *it = d->next;
            d->next = gone;
            gone = d;
        }
    }
    ulock_unlock(&devices_lock);
    while (gone) {
        struct device *next = gone->next;
        release(gone);
        gone = next;
    }
}

size_t posix_usbclient_matches(struct posix_usb_match *matches, size_t room) {
    size_t count = 0;
    ulock_lock(&devices_lock);
    for (const struct device *d = devices; d; d = d->next) {
        for (size_t i = 0; i < d->count; ++i) {
            if (count < room) {
                memcpy(matches[count].name, d->name, sizeof(d->name));
                memcpy(matches[count].alias, d->interfaces[i].alias,
                       sizeof(matches[count].alias));
            }
            ++count;
        }
    }
    ulock_unlock(&devices_lock);
    return count;
}

bool posix_usbclient_poll(aether_handle_t bus, uint64_t now) {
    if (!mapping && (now < next_scan || !open_queue())) {
        if (now >= next_scan)
            next_scan = now + SECOND;
        return false;
    }
    if (!watching && now >= next_scan)
        watching = ambus_watch(bus, reply, PREFIX, 0) == AETHER_OK;
    if (phase != IDLE && now >= deadline) {
        finish_device();
        phase = IDLE;
    }
    if (phase == IDLE && (dirty || now >= next_scan)) {
        dirty = false;
        cursor[0] = 0;
        for (struct device *d = devices; d; d = d->next)
            d->seen = false;
        request(bus, now);
    }
    struct aether_completion completion;
    aether_handle_t cap = 0;
    if (aether_queue_receive(queue, mapping, &completion, &cap) != AETHER_OK)
        return false;
    struct ambus_control msg;
    struct usb_control usb;
    if (ambus_decode(&completion, &msg) == AETHER_OK) {
        if (msg.operation == AMBUS_NOTICE)
            dirty = true;
        if (msg.operation == AMBUS_WATCH)
            watching = msg.status == AETHER_OK;
        if (msg.operation == AMBUS_ENUMERATE && phase == ENUMERATE &&
            completion.cookie == cookie) {
            if (msg.status == AETHER_OK && cap &&
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                valid_endpoint(msg.name) &&
                memcmp(cursor, msg.name, sizeof(cursor)) < 0) {
                memcpy(cursor, msg.name, sizeof(cursor));
                struct device *d = devices;
                while (d && memcmp(d->name, cursor, sizeof(cursor)))
                    d = d->next;
                if (d) {
                    d->seen = true;
                } else if ((pending = ucalloc(1, sizeof(*pending)))) {
                    memcpy(pending->name, cursor, sizeof(cursor));
                    ordinal = 0;
                    endpoint = cap;
                    cap = 0;
                }
                request(bus, now);
            } else {
                if (msg.status == AETHER_NOT_FOUND)
                    scan_finished();
                phase = IDLE;
                next_scan = now + SECOND;
            }
        }
    } else if (phase == DESCRIBE && completion.cookie == cookie && !cap &&
               usb_decode(&completion, &usb) == AETHER_OK &&
               usb.operation == USB_DESCRIBE) {
        described(&usb);
        request(bus, now);
    }
    if (cap)
        (void)aether_destroy_handle(cap);
    return true;
}
