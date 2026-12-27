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

static int probe(void *context, const char *name, aether_handle_t endpoint) {
    struct net_service *service = context;
    struct net_interface *iface = ucalloc(1, sizeof(*iface));
    if (iface == NULL)
        return AETHER_NO_MEMORY;
    int result = net_usb_device_open(&iface->device, endpoint);
    if (result != AETHER_OK) {
        ufree(iface);
        return result;
    }
    memcpy(iface->source, name, AMBUS_NAME_SIZE);
    iface->next = service->probing;
    service->probing = iface;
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
int net_usb_poll(struct net_service *service) {
    int result = ddi_discover(&service->discovery, probe, service);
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
        net_device_stop(&iface->device);
        ufree(iface);
    }
    return AETHER_OK;
}
