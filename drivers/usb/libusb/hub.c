#include <aether/string.h>
#include <aether/umalloc.h>
#include <aether/usb-bus.h>

enum hub_step {
    HUB_DESCRIPTOR,
    HUB_DEPTH,
    HUB_POWER,
    HUB_STATUS,
    HUB_CLEAR,
    HUB_RESET
};

struct hub_port {
    struct usb_port_status status;
    bool reset;
};

struct usb_hub {
    struct usb_bus child;
    struct usb_bus *parent;
    struct usb_bus_device *device;
    struct usb_host host;
    struct usb_transfer transfer;
    struct hub_port *ports;
    uint16_t changes, power_delay_ms;
    uint8_t port, change, step;
    int result;
    bool pending, done;
    int64_t deadline, scan_at;
};

static int port_status(struct usb_host *host, uint8_t port,
                       struct usb_port_status *status) {
    struct usb_hub *hub = host->state;
    if (port == 0 || port > host->ports)
        return AETHER_INVALID;
    *status = hub->ports[port].status;
    hub->ports[port].status.changed = false;
    return AETHER_OK;
}

static int port_reset(struct usb_host *host, uint8_t port) {
    struct usb_hub *hub = host->state;
    if (port == 0 || port > host->ports)
        return AETHER_INVALID;
    hub->ports[port].reset = true;
    hub->ports[port].status.enabled = false;
    return AETHER_OK;
}

static int address_device(struct usb_host *host,
                          const struct usb_topology *topology,
                          uint8_t *device) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->address(hub->parent->host, topology, device);
}

static int ep0_packet(struct usb_host *host, uint8_t device, uint16_t packet) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->ep0_packet(hub->parent->host, device,
                                              packet);
}

static int configure(struct usb_host *host, uint8_t device,
                     const struct usb_endpoint *endpoints, size_t count) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->configure(hub->parent->host, device,
                                             endpoints, count);
}

static int hub_configure(struct usb_host *host, uint8_t device, uint8_t ports,
                         bool multi_tt, uint8_t think_time) {
    struct usb_hub *hub = host->state;
    if (hub->parent->host->ops->hub_configure == NULL)
        return AETHER_NOT_SUPPORTED;
    return hub->parent->host->ops->hub_configure(hub->parent->host, device,
                                                 ports, multi_tt, think_time);
}

static int submit(struct usb_host *host, uint8_t device,
                  struct usb_transfer *transfer) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->submit(hub->parent->host, device, transfer);
}

static int cancel(struct usb_host *host, uint8_t device,
                  struct usb_transfer *transfer) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->cancel(hub->parent->host, device, transfer);
}

static int clear_halt(struct usb_host *host, uint8_t device, uint8_t endpoint) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->clear_halt(hub->parent->host, device,
                                              endpoint);
}

static int release_device(struct usb_host *host, uint8_t device) {
    struct usb_hub *hub = host->state;
    return hub->parent->host->ops->release(hub->parent->host, device);
}

static int poll(struct usb_host *host) {
    (void)host;
    return AETHER_OK;
}

static const struct usb_host_ops operations = {.port_status = port_status,
                                               .port_reset = port_reset,
                                               .address = address_device,
                                               .ep0_packet = ep0_packet,
                                               .configure = configure,
                                               .hub_configure = hub_configure,
                                               .submit = submit,
                                               .cancel = cancel,
                                               .clear_halt = clear_halt,
                                               .release = release_device,
                                               .poll = poll};

static void completed(struct usb_transfer *transfer, int result) {
    struct usb_hub *hub = transfer->context;
    hub->done = true;
    hub->result = result;
}

static int issue(struct usb_hub *hub, struct usb_setup setup, int64_t now) {
    hub->transfer = (struct usb_transfer){.buffer = &hub->device->descriptors,
                                          .length = setup.length,
                                          .type = USB_CONTROL,
                                          .setup = setup,
                                          .timeout_ms = 2000,
                                          .flags = USB_SHORT_OK,
                                          .context = hub,
                                          .complete = completed};
    hub->pending = true;
    hub->done = false;
    hub->deadline = now + INT64_C(3000000000);
    int result = submit(&hub->host, hub->device->address, &hub->transfer);
    if (result != AETHER_OK)
        hub->pending = false;
    return result;
}

int usb_hub_start(struct usb_bus *parent, struct usb_bus_device *device,
                  int64_t now) {
    if (device->topology.depth >= 5 || parent->host->ops->hub_configure == NULL)
        return AETHER_NOT_SUPPORTED;
    struct usb_hub *hub = ucalloc(1, sizeof(*hub));
    if (hub == NULL)
        return AETHER_NO_MEMORY;
    hub->parent = parent;
    hub->device = device;
    hub->host = (struct usb_host){.ops = &operations,
                                  .state = hub,
                                  .device = parent->host->device,
                                  .coherent = parent->host->coherent,
                                  .dma_limit = parent->host->dma_limit};
    device->hub = hub;
    uint16_t descriptor =
        device->topology.speed >= USB_SPEED_SUPER ? 0x2a00 : 0x2900;
    return issue(hub,
                 (struct usb_setup){.request_type = 0xa0,
                                    .request = USB_GET_DESCRIPTOR,
                                    .value = descriptor,
                                    .length = 72},
                 now);
}

static void next_port(struct usb_hub *hub, int64_t now) {
    if (hub->port == hub->host.ports) {
        hub->port = 1;
        hub->scan_at = now + INT64_C(20000000);
    } else {
        ++hub->port;
    }
    hub->step = HUB_STATUS;
}

static int advance(struct usb_hub *hub, int64_t now) {
    if (hub->pending) {
        if (!hub->done)
            return now >= hub->deadline ? AETHER_TIMED_OUT : AETHER_OK;
        hub->pending = false;
        if (hub->result != AETHER_OK)
            return hub->result;
        const uint8_t *data = (const void *)hub->device->descriptors.mapping;
        switch (hub->step) {
        case HUB_DESCRIPTOR: {
            bool super = hub->device->topology.speed >= USB_SPEED_SUPER;
            if (hub->transfer.actual < (super ? 12U : 7U) || data[2] == 0 ||
                data[1] != (super ? 0x2a : 0x29))
                return AETHER_INVALID;
            hub->host.ports = data[2];
            hub->ports = ucalloc((size_t)data[2] + 1U, sizeof(*hub->ports));
            if (hub->ports == NULL)
                return AETHER_NO_MEMORY;
            uint16_t characteristics = usb_get_le16(data + 3);
            hub->power_delay_ms = (uint16_t)(data[5] * 2U);
            int result =
                hub_configure(&hub->host, hub->device->address, data[2], false,
                              (uint8_t)((characteristics >> 5) & 3U));
            if (result == AETHER_OK)
                result =
                    usb_bus_start(&hub->child, &hub->host, hub->parent->notice,
                                  hub->parent->context);
            if (result != AETHER_OK)
                return result;
            hub->child.ids = hub->parent->ids;
            hub->child.upstream = hub->device;
            hub->port = 1;
            hub->step = super ? HUB_DEPTH : HUB_POWER;
            break;
        }
        case HUB_DEPTH:
            hub->step = HUB_POWER;
            break;
        case HUB_POWER:
            if (hub->port < hub->host.ports) {
                ++hub->port;
            } else {
                hub->step = HUB_STATUS;
                hub->port = 1;
                hub->scan_at = now + (int64_t)hub->power_delay_ms * 1000000;
            }
            break;
        case HUB_STATUS: {
            if (hub->transfer.actual != 4)
                return AETHER_INVALID;
            uint16_t value = usb_get_le16(data);
            bool super = hub->device->topology.speed >= USB_SPEED_SUPER;
            hub->changes = usb_get_le16(data + 2) & (super ? 0xf9U : 0x3fU);
            struct usb_port_status *status = &hub->ports[hub->port].status;
            status->connected = (value & 1U) != 0;
            status->enabled = (value & 2U) != 0;
            status->changed |= (hub->changes & 1U) != 0;
            status->needs_warm_reset =
                super && usb_link_needs_warm_reset(value);
            status->speed = hub->device->topology.speed >= USB_SPEED_SUPER
                                ? USB_SPEED_SUPER
                            : (value & (1U << 9)) != 0  ? USB_SPEED_LOW
                            : (value & (1U << 10)) != 0 ? USB_SPEED_HIGH
                                                        : USB_SPEED_FULL;
            if (hub->changes != 0)
                hub->step = HUB_CLEAR;
            else
                next_port(hub, now);
            break;
        }
        case HUB_CLEAR:
            hub->changes &= (uint16_t)~(1U << hub->change);
            if (hub->changes == 0)
                next_port(hub, now);
            break;
        case HUB_RESET:
            hub->step = HUB_STATUS;
            break;
        }
    }
    if (now < hub->scan_at)
        return AETHER_OK;
    struct usb_setup setup = {0};
    switch (hub->step) {
    case HUB_DEPTH:
        setup = (struct usb_setup){.request_type = 0x20,
                                   .request = 12,
                                   .value = hub->device->topology.depth};
        break;
    case HUB_POWER:
        setup = (struct usb_setup){.request_type = 0x23,
                                   .request = USB_SET_FEATURE,
                                   .value = 8,
                                   .index = hub->port};
        break;
    case HUB_STATUS:
        if (hub->ports[hub->port].reset) {
            hub->ports[hub->port].reset = false;
            hub->step = HUB_RESET;
            setup = (struct usb_setup){
                .request_type = 0x23,
                .request = USB_SET_FEATURE,
                .value = hub->ports[hub->port].status.needs_warm_reset
                             ? 28 /* BH_PORT_RESET */
                             : 4 /* PORT_RESET */,
                .index = hub->port};
        } else {
            setup = (struct usb_setup){.request_type = 0xa3,
                                       .request = USB_GET_STATUS,
                                       .index = hub->port,
                                       .length = 4};
        }
        break;
    case HUB_CLEAR: {
        /* wPortChange bit positions are not feature selectors. Bit 5
         * denotes L1 on USB 2 and a warm reset on SuperSpeed. */
        const uint16_t features[] = {
            16, 17, 18,
            19, 20, hub->device->topology.speed >= USB_SPEED_SUPER ? 29U : 23U,
            25, 26};
        for (hub->change = 0; (hub->changes & (1U << hub->change)) == 0;
             ++hub->change) {
        }
        setup = (struct usb_setup){.request_type = 0x23,
                                   .request = USB_CLEAR_FEATURE,
                                   .value = features[hub->change],
                                   .index = hub->port};
        break;
    }
    default:
        return AETHER_INVALID;
    }
    return issue(hub, setup, now);
}

int usb_hub_poll(struct usb_hub *hub, int64_t now) {
    int result = advance(hub, now);
    if (result == AETHER_OK && hub->child.host != NULL)
        result = usb_bus_poll(&hub->child, now);
    return result;
}

int usb_hub_stop(struct usb_hub *hub) {
    int result = usb_bus_stop(&hub->child);
    if (result != AETHER_OK)
        return result;
    if (hub->pending && !hub->done) {
        result = cancel(&hub->host, hub->device->address, &hub->transfer);
        if (result != AETHER_OK && result != AETHER_NOT_FOUND)
            return result;
    }
    ufree(hub->ports);
    ufree(hub);
    return AETHER_OK;
}

struct usb_bus_device *usb_hub_find(struct usb_hub *hub, uint64_t id) {
    return usb_bus_find(&hub->child, id);
}
