#include "xhci.h"
#include <aether/boot.h>
#include <aether/format.h>
#include <aether/info.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-bus.h>
#include <aether/usb-service.h>

struct controller {
    struct xhci xhci;
    struct usb_bus root;
    struct aether_device_info info;
    uint32_t index;
    bool stopping;
    struct controller *next;
};

static uint64_t device_ids;
static struct usb_server server;
/* Controllers already reported: a retry each second stays quiet. */
struct reported {
    uint32_t index[16];
    size_t count;
};
static struct reported failed, started;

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

static void report(const struct aether_device_info *info, const char *text,
                   int code) {
    char line[128];
    int length = usnprintf(line, sizeof(line), "xhci: %s (%02x:%02x.%x", text,
                           info->pci_bus, info->pci_slot, info->pci_function);
    if (length > 0 && (size_t)length < sizeof(line))
        length += usnprintf(line + length, sizeof(line) - (size_t)length,
                            code != 0 ? ", error %d)" : ")", code);
    if (length > 0)
        (void)aether_log_print(
            code != 0 ? AETHER_LOG_ERROR : AETHER_LOG_INFO, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

static bool first_report(struct reported *list, uint32_t index) {
    for (size_t i = 0; i < list->count; ++i)
        if (list->index[i] == index)
            return false;
    if (list->count < sizeof(list->index) / sizeof(list->index[0]))
        list->index[list->count++] = index;
    return true;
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
            if (result != AETHER_NOT_FOUND && first_report(&failed, info.index))
                report(&info, "cannot open the controller", result);
            ufree(controller);
            continue;
        }
        result = xhci_start(&controller->xhci);
        if (result == AETHER_OK)
            result = usb_bus_start(&controller->root, &controller->xhci.host,
                                   notice, controller);
        bool quiet = result != AETHER_OK && !first_report(&failed, info.index);
        if (controller->xhci.forced_handoff && !quiet)
            report(&info, "firmware kept the controller; taken over", 0);
        if (result != AETHER_OK) {
            char text[48];
            usnprintf(text, sizeof(text), "start failed at %s",
                      controller->xhci.step);
            if (!quiet)
                report(&info, text, result);
            if (xhci_stop(&controller->xhci) == AETHER_OK) {
                ufree(controller);
                continue;
            }
            controller->stopping = true;
        } else {
            controller->root.ids = &device_ids;
            char text[48];
            usnprintf(text, sizeof(text), "controller ready, %u ports",
                      (unsigned int)controller->xhci.host.ports);
            if (first_report(&started, info.index))
                report(&info, text, 0);
        }
        controller->info = info;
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
        for (struct controller **link = &controllers; *link != NULL;) {
            struct controller *controller = *link;
            if (!controller->stopping) {
                result = controller->xhci.failure;
                if (result == AETHER_OK)
                    result = usb_bus_poll(&controller->root, now);
                if (result != AETHER_OK) {
                    const struct xhci *xhci = &controller->xhci;
                    const char *step = xhci->failure != AETHER_OK
                                           ? xhci->step
                                           : "USB bus polling";
                    char message[80];
                    usnprintf(message, sizeof(message),
                              "controller stopped at %s (last command code %u)",
                              step, (unsigned int)xhci->command_code);
                    report(&controller->info, message,
                           xhci->failure != AETHER_OK ? xhci->failure : result);
                    controller->stopping = true;
                }
            }
            if (controller->stopping) {
                if (usb_bus_stop(&controller->root) == AETHER_OK &&
                    xhci_stop(&controller->xhci) == AETHER_OK) {
                    *link = controller->next;
                    ufree(controller);
                    continue;
                }
            }
            link = &controller->next;
        }
        result = usb_server_poll(&server, now);
        if (result != AETHER_OK)
            return result;
        bool active = false;
        for (struct controller *controller = controllers; controller != NULL;
             controller = controller->next)
            active |= controller->xhci.pending != 0;
        if (active)
            (void)aether_yield();
        else
            (void)aether_queue_wait(
                server.queue, (void *)server.mapping,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(1000000));
    }
}
