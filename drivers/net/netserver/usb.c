#include "netserver.h"
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <net/usb-rndis/rndis.h>

/* A USB backend owns the device's session; one that does not recognise the
 * device closes it again, so another driver can have it. */
int net_usb_device_open(struct net_device *device, aether_handle_t endpoint) {
    if (device == NULL)
        return AETHER_INVALID;
    memset(device, 0, sizeof(*device));
    typedef int (*backend_open)(struct net_device *, aether_handle_t);
    static const backend_open backends[] = {usb_rndis_open};
    for (size_t index = 0; index < sizeof(backends) / sizeof(backends[0]);
         ++index) {
        int result = backends[index](device, endpoint);
        if (result != AETHER_NOT_FOUND)
            return result;
    }
    return AETHER_NOT_FOUND;
}

int net_usb_start(struct net_service *service) {
    struct net_discovery *discovery = &service->discovery;
    int64_t handle = aether_queue_create(8);
    if (handle < 0)
        return (int)handle;
    discovery->queue = (aether_handle_t)handle;
    handle = aether_queue_map(discovery->queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    discovery->mapping = (uintptr_t)handle;
    handle = aether_channel_create(discovery->queue);
    if (handle < 0)
        return (int)handle;
    discovery->reply = (aether_handle_t)handle;
    return AETHER_OK;
}

static bool known(const struct net_service *service, const char *name) {
    for (const struct net_interface *iface = service->interfaces; iface != NULL;
         iface = iface->next)
        if (memcmp(iface->source, name, AMBUS_NAME_SIZE) == 0)
            return true;
    for (const struct net_interface *iface = service->probing; iface != NULL;
         iface = iface->next)
        if (memcmp(iface->source, name, AMBUS_NAME_SIZE) == 0)
            return true;
    for (size_t i = 0; i < NET_USB_IGNORED; ++i)
        if (memcmp(service->ignored[i], name, AMBUS_NAME_SIZE) == 0)
            return true;
    return false;
}

/* The oldest entry gives way: at worst a device is looked at once more. */
static void ignore(struct net_service *service, const char *name) {
    memcpy(service->ignored[service->ignored_next], name, AMBUS_NAME_SIZE);
    service->ignored_next = (service->ignored_next + 1U) % NET_USB_IGNORED;
}

/* AETHER_BUSY means another driver holds the device; it is retried later. */
static int probe(struct net_service *service, const char *name,
                 aether_handle_t endpoint) {
    struct net_interface *iface = ucalloc(1, sizeof(*iface));
    if (iface == NULL)
        return AETHER_NO_MEMORY;
    int result = net_usb_device_open(&iface->device, endpoint);
    if (result != AETHER_OK) {
        ufree(iface);
        if (result == AETHER_NOT_FOUND)
            ignore(service, name);
        return result;
    }
    memcpy(iface->source, name, AMBUS_NAME_SIZE);
    iface->next = service->probing;
    service->probing = iface;
    return AETHER_OK;
}

static int discover(struct net_service *service, int64_t now) {
    struct net_discovery *discovery = &service->discovery;
    if (!discovery->pending && now >= discovery->retry_at) {
        ++discovery->cookie;
        int result =
            ambus_enumerate(service->bus, discovery->reply, "usb/device/",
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
            result = known(service, control.name)
                         ? AETHER_OK
                         : probe(service, control.name, capability);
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

static void report(const char *name, int result) {
    char line[AMBUS_NAME_SIZE + 48];
    int length = usnprintf(line, sizeof(line), "net: %s did not start (%d)",
                           name, result);
    if (length > 0)
        (void)aether_log_print(
            AETHER_LOG_ERROR, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

/* A device joins the stack once its backend has finished bringing it up. */
int net_usb_poll(struct net_service *service, int64_t now) {
    int result = discover(service, now);
    if (result != AETHER_OK)
        return result;
    for (struct net_interface **link = &service->probing; *link != NULL;) {
        struct net_interface *iface = *link;
        result = net_device_poll(&iface->device);
        if (result == AETHER_OK)
            result = net_device_ready(&iface->device);
        if (result == AETHER_BUSY) {
            link = &iface->next;
            continue;
        }
        *link = iface->next;
        iface->next = NULL;
        if (result == AETHER_OK)
            result = net_interface_start(service, iface);
        if (result == AETHER_OK)
            continue;
        /* Unplugged mid-start is no failure; it is just gone. */
        if (result != AETHER_CLOSED)
            report(iface->source, result);
        if (result == AETHER_NOT_SUPPORTED)
            ignore(service, iface->source);
        net_device_stop(&iface->device);
        ufree(iface);
    }
    return AETHER_OK;
}
