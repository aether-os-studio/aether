#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-bus.h>

#define DEBOUNCE_NS INT64_C(100000000)
#define RESET_NS INT64_C(1000000000)
#define SCAN_NS INT64_C(20000000)
/* Reset recovery and SET_ADDRESS settle times, as long as Linux's: many
 * devices ignore requests that come sooner than the spec's 10 and 2 ms. */
#define RECOVERY_NS INT64_C(50000000)
#define ADDRESS_NS INT64_C(10000000)
#define REQUEST_NS INT64_C(3000000000)

enum port_state {
    PORT_IDLE,
    PORT_DEBOUNCE,
    PORT_RESET,
    PORT_SETTLE,
    PORT_ACTIVE,
    PORT_RETRY,
    PORT_LINK_RECOVERY
};

static void report(const struct usb_bus *bus, unsigned int port,
                   const char *text, int code) {
    char line[96];
    int length =
        bus->upstream != NULL
            ? usnprintf(line, sizeof(line), "usb: hub %llu port %u: %s",
                        (unsigned long long)bus->upstream->id, port, text)
            : usnprintf(line, sizeof(line), "usb: port %u: %s", port, text);
    if (length > 0 && code != 0 && (size_t)length < sizeof(line))
        length += usnprintf(line + length, sizeof(line) - (size_t)length,
                            " (%d)", code);
    if (length > 0)
        (void)aether_log_print(
            code != 0 ? AETHER_LOG_ERROR : AETHER_LOG_INFO, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

/* Once per connection: a device that keeps failing retries every second. */
static void report_failure(struct usb_bus *bus, unsigned int port,
                           const char *text, int code) {
    if (bus->ports[port].reported)
        return;
    bus->ports[port].reported = true;
    report(bus, port, text, code);
}

static void complete(struct usb_transfer *transfer, int status) {
    struct usb_bus_device *device = transfer->context;
    device->result = status;
    device->done = true;
}

static int request(struct usb_bus *bus, struct usb_bus_device *device,
                   uint8_t state, uint8_t operation, uint16_t value,
                   uint16_t length, int64_t now) {
    device->state = state;
    device->done = false;
    device->deadline = now + REQUEST_NS;
    device->transfer = (struct usb_transfer){
        .buffer = &device->descriptors,
        .length = length,
        .type = USB_CONTROL,
        .timeout_ms = 2000,
        .flags = USB_SHORT_OK,
        .setup = {.request_type =
                      operation == USB_GET_DESCRIPTOR ? USB_DIR_IN : 0,
                  .request = operation,
                  .value = value,
                  .length = length},
        .complete = complete,
        .context = device};
    return bus->host->ops->submit(bus->host, device->address,
                                  &device->transfer);
}

static int remove_device(struct usb_bus *bus, struct usb_bus_device *device) {
    if (device->hub != NULL) {
        int result = usb_hub_stop(device->hub);
        if (result != AETHER_OK)
            return result;
        device->hub = NULL;
    }
    if (device->address != 0) {
        int result = bus->host->ops->release(bus->host, device->address);
        if (result != AETHER_OK)
            return result;
    }
    bool published = device->published;
    device->published = false;
    if (published && bus->notice != NULL)
        bus->notice(bus->context, device, false);
    usb_dma_destroy(&device->descriptors);
    bus->ports[device->port].device = NULL;
    usb_configuration_destroy(&device->configuration);
    ufree(device);
    return AETHER_OK;
}

static int remove_port(struct usb_bus *bus, uint8_t port) {
    struct usb_bus_device *device = bus->ports[port].device;
    return device != NULL ? remove_device(bus, device) : AETHER_OK;
}

static int add_device(struct usb_bus *bus, uint8_t port, uint8_t speed,
                      int64_t now) {
    if (*bus->ids == UINT64_MAX)
        return AETHER_LIMIT;
    struct usb_bus_device *device = ucalloc(1, sizeof(*device));
    if (device == NULL)
        return AETHER_NO_MEMORY;
    device->id = ++*bus->ids;
    device->state = USB_DEVICE_HEAD;
    device->port = port;
    bus->ports[port].device = device;
    device->topology = (struct usb_topology){.root_port = port, .speed = speed};
    if (bus->upstream != NULL) {
        const struct usb_bus_device *parent = bus->upstream;
        if (parent->topology.depth >= 5) {
            (void)remove_device(bus, device);
            return AETHER_LIMIT;
        }
        device->topology = parent->topology;
        device->topology.route |= (uint32_t)(port < 15 ? port : 15)
                                  << (parent->topology.depth * 4U);
        device->topology.depth = (uint8_t)(parent->topology.depth + 1U);
        device->topology.speed = speed;
        device->topology.parent = parent->address;
        device->topology.parent_port = port;
        if (speed <= USB_SPEED_FULL &&
            parent->topology.speed == USB_SPEED_HIGH) {
            device->topology.tt_address = parent->address;
            device->topology.tt_port = port;
        }
    }
    int result =
        bus->host->ops->address(bus->host, &device->topology, &device->address);
    if (result == AETHER_OK)
        result = usb_dma_create(bus->host, USB_MAX_CONFIGURATION,
                                &device->descriptors);
    if (result != AETHER_OK) {
        (void)remove_device(bus, device);
        return result;
    }
    device->state = USB_DEVICE_ADDRESSED;
    device->deadline = now + ADDRESS_NS;
    return AETHER_OK;
}

static int advance(struct usb_bus *bus, struct usb_bus_device *device,
                   int64_t now) {
    if (device->state == USB_DEVICE_ADDRESSED)
        return now < device->deadline
                   ? AETHER_OK
                   : request(bus, device, USB_DEVICE_HEAD, USB_GET_DESCRIPTOR,
                             USB_DESC_DEVICE << 8, 8, now);
    if (!device->done)
        return now >= device->deadline ? AETHER_TIMED_OUT : AETHER_OK;
    if (device->result != AETHER_OK)
        return device->result;
    const uint8_t *data = (const void *)device->descriptors.mapping;
    uint32_t length = device->transfer.actual;
    switch (device->state) {
    case USB_DEVICE_HEAD: {
        if (length < 8 || data[0] != 18 || data[1] != USB_DESC_DEVICE)
            return AETHER_INVALID;
        uint16_t packet = data[7];
        uint8_t speed = device->topology.speed;
        if (speed >= USB_SPEED_SUPER) {
            if (packet != 9)
                return AETHER_INVALID;
            packet = 512;
        } else if ((speed == USB_SPEED_LOW && packet != 8) ||
                   (speed == USB_SPEED_HIGH && packet != 64) ||
                   (packet != 8 && packet != 16 && packet != 32 &&
                    packet != 64)) {
            return AETHER_INVALID;
        }
        int result =
            bus->host->ops->ep0_packet(bus->host, device->address, packet);
        return result == AETHER_OK
                   ? request(bus, device, USB_DEVICE_IDENTITY,
                             USB_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 18, now)
                   : result;
    }
    case USB_DEVICE_IDENTITY: {
        int result = usb_parse_identity(data, length, device->topology.speed,
                                        &device->identity);
        return result == AETHER_OK
                   ? request(bus, device, USB_DEVICE_CONFIG_HEAD,
                             USB_GET_DESCRIPTOR, USB_DESC_CONFIGURATION << 8, 9,
                             now)
                   : result;
    }
    case USB_DEVICE_CONFIG_HEAD:
        if (length < 9 || data[0] != 9 || data[1] != USB_DESC_CONFIGURATION)
            return AETHER_INVALID;
        device->configuration_length = usb_get_le16(data + 2);
        if (device->configuration_length < 9 ||
            device->configuration_length > USB_MAX_CONFIGURATION)
            return AETHER_INVALID;
        return request(bus, device, USB_DEVICE_CONFIG, USB_GET_DESCRIPTOR,
                       USB_DESC_CONFIGURATION << 8,
                       (uint16_t)device->configuration_length, now);
    case USB_DEVICE_CONFIG: {
        if (length != device->configuration_length)
            return AETHER_INVALID;
        int result = usb_parse_configuration(
            data, length, device->topology.speed, &device->configuration);
        if (result == AETHER_OK)
            result = bus->host->ops->configure(
                bus->host, device->address, device->configuration.endpoints,
                device->configuration.endpoint_count);
        return result == AETHER_OK
                   ? request(bus, device, USB_DEVICE_SET_CONFIG,
                             USB_SET_CONFIGURATION, device->configuration.value,
                             0, now)
                   : result;
    }
    case USB_DEVICE_SET_CONFIG:
        device->state = USB_DEVICE_READY;
        bool hub = device->identity.class == 9;
        for (size_t i = 0; i < device->configuration.interface_count; ++i)
            hub |= device->configuration.interfaces[i].class == 9;
        if (hub) {
            int result = usb_hub_start(bus, device, now);
            if (result != AETHER_OK)
                return result;
        }
        return AETHER_OK;
    default:
        return AETHER_INVALID;
    }
}

int usb_bus_start(struct usb_bus *bus, struct usb_host *host,
                  int (*notice)(void *, struct usb_bus_device *, bool),
                  void *context) {
    if (bus == NULL || host == NULL || host->ports == 0 || host->ops == NULL ||
        host->ops->port_status == NULL || host->ops->port_reset == NULL ||
        host->ops->address == NULL || host->ops->ep0_packet == NULL ||
        host->ops->configure == NULL || host->ops->submit == NULL ||
        host->ops->cancel == NULL || host->ops->release == NULL ||
        host->ops->poll == NULL)
        return AETHER_INVALID;
    *bus = (struct usb_bus){.host = host, .notice = notice, .context = context};
    bus->ids = &bus->generation;
    bus->ports = ucalloc((size_t)host->ports + 1U, sizeof(*bus->ports));
    if (bus->ports == NULL) {
        bus->host = NULL;
        return AETHER_NO_MEMORY;
    }
    return AETHER_OK;
}

struct usb_bus_device *usb_bus_find(struct usb_bus *bus, uint64_t id) {
    if (bus == NULL || bus->host == NULL)
        return NULL;
    for (unsigned int port = 1; port <= bus->host->ports; ++port) {
        struct usb_bus_device *device = bus->ports[port].device;
        if (device == NULL)
            continue;
        if (device->published && device->id == id)
            return device;
        struct usb_bus_device *child =
            device->hub != NULL ? usb_hub_find(device->hub, id) : NULL;
        if (child != NULL)
            return child;
    }
    return NULL;
}

int usb_bus_poll(struct usb_bus *bus, int64_t now) {
    if (bus == NULL || bus->host == NULL)
        return AETHER_INVALID;
    int result = bus->host->ops->poll(bus->host);
    if (result != AETHER_OK) {
        usb_bus_stop(bus);
        return result;
    }
    if (now >= bus->scan_at) {
        bus->scan_at = now + SCAN_NS;
        for (unsigned int i = 1; i <= bus->host->ports; ++i) {
            uint8_t port = (uint8_t)i;
            struct usb_bus_port *state = &bus->ports[port];
            struct usb_port_status status;
            result = bus->host->ops->port_status(bus->host, port, &status);
            if (result != AETHER_OK)
                return result;
            if (status.needs_warm_reset) {
                if (state->state != PORT_LINK_RECOVERY) {
                    if (state->device != NULL)
                        report(bus, port,
                               "SuperSpeed link inactive or requires reset", 0);
                    result = remove_port(bus, port);
                    if (result != AETHER_OK)
                        return result;
                    /* Unplug can briefly enter SS.Inactive on its way to
                     * RxDetect. Only reset a persistent link fault. */
                    *state =
                        (struct usb_bus_port){.state = PORT_LINK_RECOVERY,
                                              .deadline = now + DEBOUNCE_NS};
                } else if (now >= state->deadline) {
                    if (!state->reported)
                        report(bus, port, "SuperSpeed link needs warm reset",
                               0);
                    result = bus->host->ops->port_reset(bus->host, port);
                    if (result != AETHER_OK)
                        report_failure(bus, port, "warm reset failed", result);
                    state->reported = true;
                    state->deadline = now + RESET_NS;
                }
                continue;
            }
            if (state->state == PORT_LINK_RECOVERY)
                *state = (struct usb_bus_port){0};
            if (!status.connected || (status.changed && state->connected) ||
                (state->state == PORT_ACTIVE && !status.enabled)) {
                if (!status.connected && state->connected)
                    report(bus, port, "port disconnected", 0);
                else if (status.changed && state->connected)
                    report(bus, port, "port connection changed", 0);
                else if (state->state == PORT_ACTIVE && !status.enabled)
                    report(bus, port, "port disabled, enumerating again", 0);
                result = remove_port(bus, port);
                if (result != AETHER_OK)
                    return result;
                *state = (struct usb_bus_port){0};
            }
            if (!status.connected)
                continue;
            if (!state->connected) {
                report(bus, port, "device connected", 0);
                *state = (struct usb_bus_port){.connected = true,
                                               .state = PORT_DEBOUNCE,
                                               .deadline = now + DEBOUNCE_NS};
            }
            if (now < state->deadline)
                continue;
            if (state->state == PORT_DEBOUNCE || state->state == PORT_RETRY) {
                result = bus->host->ops->port_reset(bus->host, port);
                if (result != AETHER_OK)
                    report_failure(bus, port, "port reset failed", result);
                state->state = result == AETHER_OK ? PORT_RESET : PORT_RETRY;
                state->deadline = now + RESET_NS;
            } else if (state->state == PORT_RESET) {
                report_failure(bus, port, "port not enabled after reset",
                               AETHER_TIMED_OUT);
                state->state = PORT_RETRY;
                state->deadline = now + RESET_NS;
            }
        }
    }
    for (unsigned int i = 1; i <= bus->host->ports; ++i) {
        struct usb_bus_port *state = &bus->ports[i];
        if (state->state != PORT_RESET && state->state != PORT_SETTLE)
            continue;
        struct usb_port_status status;
        result = bus->host->ops->port_status(bus->host, (uint8_t)i, &status);
        if (result != AETHER_OK || !status.connected || !status.enabled ||
            status.needs_warm_reset) {
            if (state->state == PORT_SETTLE) {
                state->state = PORT_RETRY;
                state->deadline = now + RESET_NS;
            }
            continue;
        }
        if (state->state == PORT_RESET) {
            state->state = PORT_SETTLE;
            state->deadline = now + RECOVERY_NS;
        } else if (now >= state->deadline) {
            result = add_device(bus, (uint8_t)i, status.speed, now);
            if (result != AETHER_OK)
                report_failure(bus, i, "cannot address the device", result);
            state->state = result == AETHER_OK ? PORT_ACTIVE : PORT_RETRY;
            state->deadline = now + RESET_NS;
        }
    }
    for (unsigned int i = 1; i <= bus->host->ports; ++i) {
        struct usb_bus_device *device = bus->ports[i].device;
        if (device == NULL)
            continue;
        if (device->state == USB_DEVICE_READY) {
            result = AETHER_OK;
            if (!device->published) {
                device->published = true;
                result = bus->notice != NULL
                             ? bus->notice(bus->context, device, true)
                             : AETHER_OK;
                device->published = result == AETHER_OK;
                if (result == AETHER_NO_MEMORY || result == AETHER_BUSY)
                    continue;
            }
            if (result == AETHER_OK && device->hub != NULL)
                result = usb_hub_poll(device->hub, now);
        } else {
            result = advance(bus, device, now);
        }
        if (result != AETHER_OK) {
            static const char *const steps[] = {
                [USB_DEVICE_EMPTY] = "setup failed",
                [USB_DEVICE_ADDRESSED] = "setup failed",
                [USB_DEVICE_HEAD] = "device descriptor head failed",
                [USB_DEVICE_IDENTITY] = "device descriptor failed",
                [USB_DEVICE_CONFIG_HEAD] = "configuration head failed",
                [USB_DEVICE_CONFIG] = "configuration failed",
                [USB_DEVICE_SET_CONFIG] = "set configuration failed",
                [USB_DEVICE_READY] = "hub or driver start failed"};
            report_failure(
                bus, i,
                steps[device->state <= USB_DEVICE_READY ? device->state
                                                        : USB_DEVICE_EMPTY],
                result);
            struct usb_bus_port *port = &bus->ports[i];
            result = remove_device(bus, device);
            if (result != AETHER_OK)
                return result;
            port->state = PORT_RETRY;
            port->deadline = now + RESET_NS;
        }
    }
    return AETHER_OK;
}

int usb_bus_stop(struct usb_bus *bus) {
    if (bus == NULL || bus->host == NULL)
        return AETHER_OK;
    int result = AETHER_OK;
    for (unsigned int i = 1; i <= bus->host->ports; ++i)
        if (remove_port(bus, (uint8_t)i) != AETHER_OK)
            result = AETHER_BUSY;
    if (result != AETHER_OK)
        return result;
    ufree(bus->ports);
    bus->ports = NULL;
    bus->host = NULL;
    return AETHER_OK;
}
