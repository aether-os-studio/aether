#include "xhci.h"
#include <aether/boot.h>
#include <aether/info.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-bus.h>
#include <aether/usb-service.h>

struct controller {
    struct xhci xhci;
    struct usb_bus root;
    uint32_t index;
    struct controller *next;
};

static uint64_t device_ids;
static struct usb_server server;

static char *decimal(char *end, uint64_t value) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0);
    while (count != 0)
        *end++ = digits[--count];
    return end;
}

static int notice(void *context, struct usb_bus_device *device, bool attached) {
    struct controller *controller = context;
    if (attached) {
        int result = usb_server_attach(&server, &controller->xhci.host, device);
        if (result != AETHER_OK)
            return result;
    } else {
        usb_server_detach(&server, device->id);
    }
    char message[64];
    const char *prefix = attached ? "usb: device configured id="
                                  : "usb: device disconnected id=";
    char *end = message;
    while (*prefix != 0)
        *end++ = *prefix++;
    end = decimal(end, device->id);
    (void)aether_log_print(AETHER_LOG_INFO, message, (size_t)(end - message));
    return AETHER_OK;
}

static bool busy(const struct xhci *xhci) {
    for (unsigned int slot = 1; slot <= xhci->slots; ++slot)
        if (xhci->devices[slot] != NULL)
            for (size_t endpoint = 1; endpoint < 32; ++endpoint)
                if (xhci->devices[slot]->endpoints[endpoint] != NULL &&
                    xhci->devices[slot]->endpoints[endpoint]->transfer != NULL)
                    return true;
    return false;
}

static void discover(struct controller **controllers,
                     aether_handle_t authority) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        if (aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &info,
                                   sizeof(info)) != sizeof(info))
            return;
        if (info.kind != AETHER_DEVICE_PCI_BAR || info.pci_bar != 0)
            continue;
        struct controller *found = *controllers;
        while (found != NULL && found->index != info.index)
            found = found->next;
        if (found != NULL)
            continue;
        struct controller *controller = ucalloc(1, sizeof(*controller));
        if (controller == NULL)
            return;
        int result = xhci_pci_open(&controller->xhci, authority, &info);
        if (result != AETHER_OK) {
            ufree(controller);
            continue;
        }
        result = xhci_start(&controller->xhci);
        if (result == AETHER_OK)
            result = usb_bus_start(&controller->root, &controller->xhci.host,
                                   notice, controller);
        if (result != AETHER_OK) {
            if (xhci_stop(&controller->xhci) == AETHER_OK) {
                ufree(controller);
                continue;
            }
            controller->xhci.failed = true;
        } else {
            controller->root.ids = &device_ids;
            const char ready[] = "xhci: controller ready";
            (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1U);
        }
        controller->index = info.index;
        controller->next = *controllers;
        *controllers = controller;
    }
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->devices == 0 || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int result = usb_server_start(&server, bootstrap->endpoint);
    if (result != AETHER_OK)
        return result;
    struct controller *controllers = NULL;
    int64_t discover_at = 0;
    for (;;) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= discover_at) {
            discover_at = now + INT64_C(1000000000);
            discover(&controllers, bootstrap->devices);
        }
        bool active = false;
        for (struct controller **link = &controllers; *link != NULL;) {
            struct controller *controller = *link;
            result = controller->xhci.failed
                         ? AETHER_CLOSED
                         : usb_bus_poll(&controller->root, now);
            if (result != AETHER_OK) {
                controller->xhci.failed = true;
                if (usb_bus_stop(&controller->root) == AETHER_OK &&
                    xhci_stop(&controller->xhci) == AETHER_OK) {
                    *link = controller->next;
                    ufree(controller);
                    continue;
                }
            } else {
                active |= busy(&controller->xhci);
            }
            link = &controller->next;
        }
        result = usb_server_poll(&server, now);
        if (result != AETHER_OK)
            return result;
        if (active)
            (void)aether_yield();
        else
            (void)aether_queue_wait(
                server.queue, (void *)server.mapping,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(1000000));
    }
}
