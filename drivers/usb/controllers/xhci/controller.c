#include "xhci.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#define OP_COMMAND 0x00U
#define OP_STATUS 0x04U
#define OP_PAGESIZE 0x08U
#define OP_CRCR 0x18U
#define OP_DCBAAP 0x30U
#define OP_CONFIG 0x38U
#define OP_PORTS 0x400U
#define PORT_RW ((1U << 9) | (3U << 14) | (7U << 25))
#define PORT_CHANGES (0x7fU << 17)
#define TIMEOUT_NS INT64_C(1000000000)
/* Some AMD controllers take seconds to come out of reset (Linux allows 10). */
#define RESET_TIMEOUT_NS INT64_C(10000000000)
#define TRB_CHAIN (1U << 4)
#define TRB_IOC (1U << 5)
#define TRB_ISP (1U << 2)
#define COMP_CONTEXT_STATE_ERROR 19U

static int poll_events(struct xhci *xhci, int64_t now);
static int clear_halt(struct usb_host *host, uint8_t slot, uint8_t address);

static int wait_bits_for(struct xhci *xhci, uint32_t offset, uint32_t mask,
                         uint32_t value, int64_t timeout) {
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + timeout;
    do {
        uint32_t current = xhci_read(xhci, offset);
        if (current == UINT32_MAX)
            return AETHER_CLOSED;
        if ((current & mask) == value)
            return AETHER_OK;
        (void)aether_yield();
    } while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    return AETHER_TIMED_OUT;
}

static int wait_bits(struct xhci *xhci, uint32_t offset, uint32_t mask,
                     uint32_t value) {
    return wait_bits_for(xhci, offset, mask, value, TIMEOUT_NS);
}

static void wait_ns(int64_t ns) {
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + ns;
    while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_yield();
}

static int halt(struct xhci *xhci) {
    xhci_write(xhci, xhci->operational + OP_COMMAND, 0);
    int result = wait_bits(xhci, xhci->operational + OP_STATUS, 1, 1);
    if (result == AETHER_OK)
        xhci->halted = true;
    return result;
}

static int fail_controller(struct xhci *xhci, const char *step, int error) {
    if (xhci->failure == AETHER_OK) {
        xhci->step = step;
        xhci->failure = error;
    }
    return xhci->halted ? AETHER_OK : halt(xhci);
}

static int command(struct xhci *xhci, uint8_t type, uint8_t slot,
                   uint8_t endpoint, uint64_t parameter) {
    if (xhci->failure != AETHER_OK || xhci->command_pending)
        return xhci->failure != AETHER_OK ? AETHER_CLOSED : AETHER_BUSY;
    struct xhci_ring_batch batch;
    int result = xhci_ring_begin(&xhci->commands, 1, &batch);
    if (result != AETHER_OK)
        return result;
    xhci->command_pointer =
        xhci->commands.address + (uint64_t)batch.first * 16U;
    xhci->command_pending = true;
    xhci->command_code = 0;
    (void)xhci_ring_append(
        &xhci->commands, &batch,
        (struct xhci_trb){.parameter = parameter,
                          .control = (uint32_t)type << 10 |
                                     (uint32_t)slot << 24 |
                                     (uint32_t)endpoint << 16});
    (void)xhci_ring_publish(&xhci->commands, &batch);
    result = usb_dma_sync(&xhci->host, &xhci->core, 4096, 4096,
                          AETHER_DMA_TO_DEVICE);
    if (result == AETHER_OK) {
        xhci_write(xhci, xhci->doorbells, 0);
        int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + TIMEOUT_NS;
        while (xhci->command_pending &&
               aether_clock(AETHER_CLOCK_MONOTONIC) < deadline) {
            result = poll_events(xhci, aether_clock(AETHER_CLOCK_MONOTONIC));
            if (result != AETHER_OK)
                break;
            if (xhci->command_pending)
                (void)aether_yield();
        }
        if (result == AETHER_OK && xhci->command_pending)
            result = AETHER_TIMED_OUT;
    }
    if (result != AETHER_OK) {
        (void)fail_controller(xhci, "command ring", result);
        return result;
    }
    return xhci->command_code == 1 ? AETHER_OK : AETHER_FAULT;
}

static uint32_t *input_context(struct xhci *xhci, struct xhci_device *device,
                               uint8_t index) {
    return (void *)(device->contexts.mapping + 4096U +
                    (size_t)index * xhci->context_size);
}

static uint32_t *output_context(struct xhci *xhci, struct xhci_device *device,
                                uint8_t index) {
    return (void *)(device->contexts.mapping +
                    (size_t)index * xhci->context_size);
}

static int context_command(struct xhci *xhci, struct xhci_device *device,
                           uint8_t slot, uint8_t type) {
    int result = usb_dma_sync(&xhci->host, &device->contexts, 0, 8192,
                              AETHER_DMA_BIDIRECTIONAL);
    if (result == AETHER_OK)
        result = command(xhci, type, slot, 0, device->contexts.address + 4096U);
    if (result == AETHER_OK)
        result = usb_dma_sync(&xhci->host, &device->contexts, 0, 4096,
                              AETHER_DMA_FROM_DEVICE);
    return result;
}

static void endpoint_context(uint32_t *context, struct xhci_endpoint *endpoint,
                             uint8_t type, uint16_t packet, uint8_t interval,
                             uint8_t burst, uint8_t mult, uint16_t payload) {
    endpoint->packet = packet;
    context[0] = (uint32_t)interval << 16 | (uint32_t)mult << 8;
    context[1] = 3U << 1 | (uint32_t)type << 3 | (uint32_t)burst << 8 |
                 (uint32_t)packet << 16;
    context[2] = (uint32_t)endpoint->dma.address | 1U;
    context[3] = (uint32_t)(endpoint->dma.address >> 32);
    context[4] = (type == 2 || type == 6 ? 3072U : 8U) | (uint32_t)payload
                                                             << 16;
}

static void finish(struct xhci *xhci, struct xhci_endpoint *endpoint,
                   int status, uint32_t actual) {
    struct usb_transfer *transfer = endpoint->transfer;
    if (transfer == NULL)
        return;
    endpoint->transfer = NULL;
    --xhci->pending;
    (void)xhci_ring_retire(&endpoint->ring, endpoint->trbs);
    endpoint->trbs = 0;
    transfer->actual = actual;
    transfer->complete(transfer, status);
}

static void free_device(struct xhci_device *device) {
    for (size_t i = 1; i < 32; ++i) {
        if (device->endpoints[i] == NULL)
            continue;
        usb_dma_destroy(&device->endpoints[i]->dma);
        ufree(device->endpoints[i]);
    }
    ufree(device->endpoints);
    usb_dma_destroy(&device->contexts);
    ufree(device);
}

static int release_device(struct usb_host *host, uint8_t slot) {
    struct xhci *xhci = host->state;
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] == NULL)
        return AETHER_NOT_FOUND;
    int result = xhci->halted ? AETHER_OK : command(xhci, 10, slot, 0, 0);
    if (result != AETHER_OK && !xhci->halted) {
        result = fail_controller(xhci, "disable slot", result);
        if (result != AETHER_OK)
            return result;
    }
    struct xhci_device *device = xhci->devices[slot];
    xhci->devices[slot] = NULL;
    for (size_t i = 1; i < 32; ++i)
        if (device->endpoints[i] != NULL)
            finish(xhci, device->endpoints[i], AETHER_CLOSED, 0);
    ((uint64_t *)xhci->core.mapping)[slot] = 0;
    free_device(device);
    return AETHER_OK;
}

static int address_device(struct usb_host *host,
                          const struct usb_topology *topology, uint8_t *out) {
    struct xhci *xhci = host->state;
    if (topology == NULL || topology->root_port == 0 ||
        topology->root_port > host->ports || topology->speed < USB_SPEED_LOW ||
        topology->speed > USB_SPEED_SUPER_PLUS)
        return AETHER_INVALID;
    int result = command(xhci, 9, 0, xhci->slot_type[topology->root_port], 0);
    if (result != AETHER_OK)
        return result;
    uint8_t slot = xhci->command_slot;
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] != NULL)
        return AETHER_FAULT;
    struct xhci_device *device = ucalloc(1, sizeof(*device));
    if (device == NULL) {
        (void)command(xhci, 10, slot, 0, 0);
        return AETHER_NO_MEMORY;
    }
    device->endpoints = ucalloc(32, sizeof(*device->endpoints));
    if (device->endpoints == NULL) {
        ufree(device);
        (void)command(xhci, 10, slot, 0, 0);
        return AETHER_NO_MEMORY;
    }
    xhci->devices[slot] = device;
    device->port = topology->root_port;
    result = usb_dma_create(host, 8192, &device->contexts);
    struct xhci_endpoint *ep0 = ucalloc(1, sizeof(*ep0));
    device->endpoints[1] = ep0;
    if (ep0 == NULL)
        result = AETHER_NO_MEMORY;
    if (result == AETHER_OK)
        result = usb_dma_create(host, 4096, &ep0->dma);
    if (result == AETHER_OK) {
        xhci_ring_init(&ep0->ring, (void *)ep0->dma.mapping, ep0->dma.address);
        result = usb_dma_sync(host, &ep0->dma, 0, 4096, AETHER_DMA_TO_DEVICE);
    }
    if (result == AETHER_OK) {
        static const uint8_t speeds[] = {0, 2, 1, 3, 4, 5};
        uint32_t *control = input_context(xhci, device, 0);
        control[1] = 3;
        uint32_t *slot_context = input_context(xhci, device, 1);
        slot_context[0] = topology->route |
                          (uint32_t)speeds[topology->speed] << 20 | 1U << 27;
        slot_context[1] = (uint32_t)topology->root_port << 16;
        slot_context[2] = topology->tt_address | (uint32_t)topology->tt_port
                                                     << 8;
        uint16_t packet = topology->speed >= USB_SPEED_SUPER  ? 512
                          : topology->speed == USB_SPEED_HIGH ? 64
                                                              : 8;
        endpoint_context(input_context(xhci, device, 2), ep0, 4, packet, 0, 0,
                         0, 0);
        ((uint64_t *)xhci->core.mapping)[slot] = device->contexts.address;
        result = usb_dma_sync(host, &xhci->core, 0, 4096, AETHER_DMA_TO_DEVICE);
        if (result == AETHER_OK)
            result = context_command(xhci, device, slot, 11);
    }
    if (result != AETHER_OK) {
        (void)release_device(host, slot);
        return result;
    }
    *out = slot;
    return AETHER_OK;
}

static int ep0_packet(struct usb_host *host, uint8_t slot, uint16_t packet) {
    struct xhci *xhci = host->state;
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] == NULL ||
        (packet != 8 && packet != 16 && packet != 32 && packet != 64 &&
         packet != 512))
        return AETHER_INVALID;
    struct xhci_device *device = xhci->devices[slot];
    memset((void *)(device->contexts.mapping + 4096), 0, 4096);
    input_context(xhci, device, 0)[1] = 2;
    uint32_t *context = input_context(xhci, device, 2);
    memcpy(context, output_context(xhci, device, 1), xhci->context_size);
    context[1] = (context[1] & 0xffffU) | (uint32_t)packet << 16;
    return context_command(xhci, device, slot, 13);
}

static int configure(struct usb_host *host, uint8_t slot,
                     const struct usb_endpoint *endpoints, size_t count) {
    struct xhci *xhci = host->state;
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] == NULL ||
        count > USB_MAX_ENDPOINTS)
        return AETHER_INVALID;
    struct xhci_device *device = xhci->devices[slot];
    memset((void *)(device->contexts.mapping + 4096), 0, 4096);
    memcpy(input_context(xhci, device, 1), output_context(xhci, device, 0),
           xhci->context_size);
    uint32_t mask = 1;
    uint8_t last = 1;
    for (size_t i = 0; i < count; ++i) {
        const struct usb_endpoint *config = &endpoints[i];
        uint8_t id =
            (uint8_t)((config->address & 15U) * 2U + (config->address >> 7));
        if (id < 2 || id > 31 || (mask & (UINT32_C(1) << id)) != 0 ||
            config->type == USB_CONTROL)
            return AETHER_INVALID;
        if (device->endpoints[id] != NULL)
            return AETHER_EXISTS;
        struct xhci_endpoint *endpoint = ucalloc(1, sizeof(*endpoint));
        if (endpoint == NULL)
            return AETHER_NO_MEMORY;
        device->endpoints[id] = endpoint;
        if (endpoint->dma.memory != 0)
            return AETHER_EXISTS;
        int result = usb_dma_create(host, 4096, &endpoint->dma);
        if (result != AETHER_OK)
            return result;
        xhci_ring_init(&endpoint->ring, (void *)endpoint->dma.mapping,
                       endpoint->dma.address);
        result =
            usb_dma_sync(host, &endpoint->dma, 0, 4096, AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;
        uint8_t type = config->type == USB_BULK        ? 2
                       : config->type == USB_INTERRUPT ? 3
                                                       : 1;
        if ((config->address & USB_DIR_IN) != 0)
            type = (uint8_t)(type + 4U);
        endpoint->type = config->type;
        uint8_t interval = config->interval;
        uint8_t speed =
            (uint8_t)((input_context(xhci, device, 1)[0] >> 20) & 15U);
        if (config->type == USB_BULK) {
            interval = 0;
        } else if (speed == 1 || speed == 2) {
            if (config->type == USB_ISOCHRONOUS) {
                interval = (uint8_t)(interval + 2U);
            } else {
                interval = 3;
                for (uint32_t value = 2; value <= config->interval; value <<= 1)
                    ++interval;
            }
        } else {
            --interval;
        }
        endpoint_context(input_context(xhci, device, (uint8_t)(id + 1U)),
                         endpoint, type, config->max_packet, interval,
                         config->burst, config->mult,
                         config->bytes_per_interval);
        mask |= UINT32_C(1) << id;
        if (id > last)
            last = id;
    }
    uint32_t *slot_context = input_context(xhci, device, 1);
    slot_context[0] = (slot_context[0] & ~(31U << 27)) | (uint32_t)last << 27;
    input_context(xhci, device, 0)[1] = mask;
    return context_command(xhci, device, slot, 12);
}

static int hub_configure(struct usb_host *host, uint8_t slot, uint8_t ports,
                         bool multi_tt, uint8_t think_time) {
    struct xhci *xhci = host->state;
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] == NULL ||
        ports == 0)
        return AETHER_INVALID;
    struct xhci_device *device = xhci->devices[slot];
    memset((void *)(device->contexts.mapping + 4096), 0, 4096);
    uint32_t *context = input_context(xhci, device, 1);
    memcpy(context, output_context(xhci, device, 0), xhci->context_size);
    context[0] |= 1U << 26 | (multi_tt ? 1U << 25 : 0);
    context[1] = (context[1] & 0xffffffU) | (uint32_t)ports << 24;
    context[2] = (context[2] & ~(3U << 16)) | (uint32_t)(think_time & 3U) << 16;
    input_context(xhci, device, 0)[1] = 1;
    return context_command(xhci, device, slot, 13);
}

static bool needs_warm_reset(const struct xhci *xhci, uint8_t port,
                             uint32_t value) {
    return xhci->port_major[port] >= 3 &&
           ((value & (1U << 24)) != 0 /* Cold Attach Status */ ||
            usb_link_needs_warm_reset(value));
}

static int port_status(struct usb_host *host, uint8_t port,
                       struct usb_port_status *status) {
    struct xhci *xhci = host->state;
    if (port == 0 || port > host->ports || status == NULL ||
        xhci->failure != AETHER_OK)
        return AETHER_INVALID;
    uint32_t offset =
        xhci->operational + OP_PORTS + (uint32_t)(port - 1U) * 16U;
    uint32_t value = xhci_read(xhci, offset);
    if (value == UINT32_MAX)
        return AETHER_CLOSED;
    uint8_t raw = (uint8_t)((value >> 10) & 15U);
    static const uint8_t speeds[] = {0,
                                     USB_SPEED_FULL,
                                     USB_SPEED_LOW,
                                     USB_SPEED_HIGH,
                                     USB_SPEED_SUPER,
                                     USB_SPEED_SUPER_PLUS};
    *status = (struct usb_port_status){
        .connected = (value & 1U) != 0,
        .enabled = (value & 2U) != 0,
        .changed = (value & (1U << 17)) != 0,
        .speed = raw < sizeof(speeds) ? speeds[raw] : 0,
        .needs_warm_reset = needs_warm_reset(xhci, port, value)};
    if ((value & PORT_CHANGES) != 0)
        xhci_write(xhci, offset, (value & PORT_RW) | (value & PORT_CHANGES));
    return AETHER_OK;
}

static int port_reset(struct usb_host *host, uint8_t port) {
    struct xhci *xhci = host->state;
    if (port == 0 || port > host->ports || xhci->failure != AETHER_OK)
        return AETHER_INVALID;
    uint32_t offset =
        xhci->operational + OP_PORTS + (uint32_t)(port - 1U) * 16U;
    uint32_t value = xhci_read(xhci, offset);
    if (value == UINT32_MAX)
        return AETHER_CLOSED;
    bool warm = needs_warm_reset(xhci, port, value);
    if (!warm && (value & 1U) == 0)
        return AETHER_CLOSED;
    if (!warm && xhci->port_major[port] >= 3 && (value & 2U) != 0)
        return AETHER_OK;
    xhci_write(xhci, offset,
               (value & PORT_RW) |
                   (xhci->port_major[port] >= 3 ? 1U << 31 : 1U << 4));
    return AETHER_OK;
}

static int submit(struct usb_host *host, uint8_t slot,
                  struct usb_transfer *transfer) {
    struct xhci *xhci = host->state;
    int result = usb_transfer_validate(transfer);
    if (result != AETHER_OK)
        return result;
    if (xhci->failure != AETHER_OK || slot == 0 || slot > xhci->slots ||
        xhci->devices[slot] == NULL)
        return AETHER_CLOSED;
    if (transfer->type == USB_ISOCHRONOUS)
        return AETHER_NOT_SUPPORTED;
    uint8_t id = transfer->endpoint == 0
                     ? 1
                     : (uint8_t)((transfer->endpoint & 15U) * 2U +
                                 (transfer->endpoint >> 7));
    struct xhci_endpoint *endpoint = xhci->devices[slot]->endpoints[id];
    if (endpoint == NULL || endpoint->dma.memory == 0 ||
        (id != 1 && transfer->type != endpoint->type))
        return AETHER_INVALID;
    if (endpoint->halted) {
        if (id != 1)
            return USB_STALL;
        result = clear_halt(host, slot, 0);
        if (result != AETHER_OK)
            return result;
    }
    if (endpoint->transfer != NULL)
        return AETHER_BUSY;
    uint64_t address = transfer->length != 0
                           ? transfer->buffer->address + transfer->offset
                           : 0;
    uint32_t first_length = 65536U - (uint32_t)(address & 65535U);
    uint16_t data_trbs =
        (uint16_t)(((address & 65535U) + transfer->length + 65535U) / 65536U);
    if (data_trbs == 0)
        data_trbs = 1;
    if (transfer->type == USB_CONTROL && transfer->length == 0)
        data_trbs = 0;
    uint16_t count =
        (uint16_t)(data_trbs + (transfer->type == USB_CONTROL ? 2U : 0U));
    struct xhci_ring_batch batch;
    result = xhci_ring_begin(&endpoint->ring, count, &batch);
    if (result != AETHER_OK)
        return result;
    bool input = (transfer->type == USB_CONTROL ? transfer->setup.request_type
                                                : transfer->endpoint) &
                 USB_DIR_IN;
    if (transfer->length != 0) {
        result = usb_dma_sync(
            host, transfer->buffer, transfer->offset, transfer->length,
            input ? AETHER_DMA_FROM_DEVICE : AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;
    }
    if (transfer->type == USB_CONTROL) {
        uint8_t setup[8];
        usb_setup_encode(setup, &transfer->setup);
        uint64_t encoded = (uint64_t)usb_get_le32(setup) |
                           (uint64_t)usb_get_le32(setup + 4) << 32;
        (void)xhci_ring_append(
            &endpoint->ring, &batch,
            (struct xhci_trb){
                .parameter = encoded,
                .status = 8,
                .control =
                    2U << 10 | 1U << 6 |
                    (transfer->length == 0 ? 0 : (input ? 3U : 2U) << 16)});
    }
    uint32_t remaining = transfer->length;
    for (uint16_t i = 0; i < data_trbs; ++i) {
        uint32_t take = remaining < first_length ? remaining : first_length;
        uint32_t packets =
            (transfer->length + endpoint->packet - 1U) / endpoint->packet -
            (transfer->length - remaining + take) / endpoint->packet;
        if (i + 1U == data_trbs)
            packets = 0;
        if (packets > 31)
            packets = 31;
        bool control = transfer->type == USB_CONTROL;
        /* Setup, data and status are separate TDs: only data TRBs chain, and
         * only to each other. The status TRB alone interrupts. */
        (void)xhci_ring_append(
            &endpoint->ring, &batch,
            (struct xhci_trb){
                .parameter = address,
                .status = take | packets << 17,
                .control = (control && i == 0 ? 3U : 1U) << 10 | TRB_ISP |
                           (control && input && i == 0 ? 1U << 16 : 0) |
                           (i + 1U < data_trbs ? TRB_CHAIN
                            : control          ? 0
                                               : TRB_IOC)});
        address += take;
        remaining -= take;
        first_length = 65536;
    }
    if (transfer->type == USB_CONTROL)
        (void)xhci_ring_append(
            &endpoint->ring, &batch,
            (struct xhci_trb){
                .control = 4U << 10 | TRB_IOC |
                           (transfer->length == 0 || !input ? 1U << 16 : 0)});
    endpoint->first = batch.first;
    endpoint->last =
        (uint16_t)((batch.first + count - 1U) % (XHCI_RING_TRBS - 1U));
    endpoint->trbs = count;
    endpoint->short_packet = false;
    endpoint->actual = 0;
    endpoint->transfer = transfer;
    endpoint->deadline = transfer->timeout_ms
                             ? aether_clock(AETHER_CLOCK_MONOTONIC) +
                                   (int64_t)transfer->timeout_ms * 1000000
                             : INT64_MAX;
    (void)xhci_ring_publish(&endpoint->ring, &batch);
    result = usb_dma_sync(host, &endpoint->dma, 0, 4096, AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        endpoint->transfer = NULL;
        (void)xhci_ring_retire(&endpoint->ring, count);
        (void)fail_controller(xhci, "transfer ring DMA sync", result);
        return result;
    }
    if (xhci->pending++ == 0 || endpoint->deadline < xhci->deadline)
        xhci->deadline = endpoint->deadline;
    xhci_write(xhci, xhci->doorbells + (uint32_t)slot * 4U, id);
    return AETHER_OK;
}

static int restart_endpoint(struct xhci *xhci, uint8_t slot, uint8_t id) {
    struct xhci_endpoint *endpoint = xhci->devices[slot]->endpoints[id];
    xhci_ring_init(&endpoint->ring, (void *)endpoint->dma.mapping,
                   endpoint->dma.address);
    endpoint->trbs = 0;
    int result = usb_dma_sync(&xhci->host, &endpoint->dma, 0, 4096,
                              AETHER_DMA_TO_DEVICE);
    return result == AETHER_OK
               ? command(xhci, 16, slot, id, endpoint->dma.address | 1U)
               : result;
}

static int cancel_status(struct usb_host *host, uint8_t slot,
                         struct usb_transfer *transfer, int status) {
    struct xhci *xhci = host->state;
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] == NULL)
        return AETHER_CLOSED;
    for (uint8_t id = 1; id < 32; ++id) {
        struct xhci_endpoint *endpoint = xhci->devices[slot]->endpoints[id];
        if (endpoint == NULL || endpoint->transfer != transfer)
            continue;
        if (xhci->halted) {
            finish(xhci, endpoint, AETHER_CLOSED, 0);
            return AETHER_OK;
        }
        int result = command(xhci, 15, slot, id, 0);
        /* The command wait can consume the transfer event. A transfer that
         * halted the endpoint then makes Stop Endpoint reject its state. */
        if (result != AETHER_OK &&
            (xhci->failure != AETHER_OK ||
             xhci->command_code != COMP_CONTEXT_STATE_ERROR ||
             endpoint->transfer == transfer))
            return result;
        if (endpoint->transfer != transfer)
            return AETHER_OK;
        endpoint->transfer = NULL;
        --xhci->pending;
        (void)xhci_ring_retire(&endpoint->ring, endpoint->trbs);
        endpoint->trbs = 0;
        result = restart_endpoint(xhci, slot, id);
        transfer->actual = 0;
        transfer->complete(transfer, result == AETHER_OK ? status : result);
        return result;
    }
    return AETHER_NOT_FOUND;
}

static int cancel(struct usb_host *host, uint8_t slot,
                  struct usb_transfer *transfer) {
    return cancel_status(host, slot, transfer, AETHER_INTERRUPTED);
}

static int clear_halt(struct usb_host *host, uint8_t slot, uint8_t address) {
    struct xhci *xhci = host->state;
    uint8_t id =
        address == 0 ? 1 : (uint8_t)((address & 15U) * 2U + (address >> 7));
    if (slot == 0 || slot > xhci->slots || xhci->devices[slot] == NULL ||
        id == 0 || (address & 0x70U) != 0)
        return AETHER_INVALID;
    struct xhci_endpoint *endpoint = xhci->devices[slot]->endpoints[id];
    if (endpoint == NULL || endpoint->dma.memory == 0 ||
        endpoint->transfer != NULL)
        return AETHER_BUSY;
    if (!endpoint->halted)
        return AETHER_OK;
    int result = command(xhci, 14, slot, id, 0);
    if (result == AETHER_OK)
        result = restart_endpoint(xhci, slot, id);
    if (result == AETHER_OK)
        endpoint->halted = false;
    return result;
}

/* Bytes moved by a bulk or interrupt TD that ended short in its TRB `trb`:
 * the TRBs before it in full, and this one less its residue. */
static uint32_t short_actual(const struct usb_transfer *transfer,
                             unsigned int trb, uint32_t residue) {
    uint64_t address = transfer->buffer->address + transfer->offset;
    uint32_t first = 65536U - (uint32_t)(address & 65535U);
    uint64_t before = trb == 0 ? 0 : first + (uint64_t)(trb - 1U) * 65536U;
    if (before >= transfer->length)
        return transfer->length;
    uint32_t size = transfer->length - (uint32_t)before;
    uint32_t limit = trb == 0 ? first : 65536U;
    if (size > limit)
        size = limit;
    return (uint32_t)before + (residue < size ? size - residue : 0);
}

static int transfer_event(struct xhci *xhci, const struct xhci_trb *event) {
    uint8_t slot = (uint8_t)(event->control >> 24);
    uint8_t id = (uint8_t)((event->control >> 16) & 31U);
    if (slot == 0 || slot > xhci->slots || id == 0 ||
        xhci->devices[slot] == NULL)
        return AETHER_OK;
    struct xhci_endpoint *endpoint = xhci->devices[slot]->endpoints[id];
    struct usb_transfer *transfer =
        endpoint != NULL ? endpoint->transfer : NULL;
    if (transfer == NULL)
        return AETHER_OK;
    uint8_t code = (uint8_t)(event->status >> 24);
    /* Stop Endpoint owns this completion. Its event may point at a Link
     * TRB and the transfer length may be invalid. */
    if (code == 26 || code == 27 || code == 28)
        return AETHER_OK;
    int index = xhci_ring_index(&endpoint->ring, event->parameter);
    uint32_t residue = event->status & 0xffffffU;
    if (index < 0)
        return AETHER_FAULT;
    unsigned int position =
        ((unsigned int)index + 255U - endpoint->first) % 255U;
    /* Some controllers follow a short packet with an event for the TD's last
     * TRB (Linux's XHCI_SPURIOUS_SUCCESS); by then that TD is finished. */
    if (position >= endpoint->trbs)
        return AETHER_OK;
    if (residue > transfer->length)
        return AETHER_FAULT;
    uint32_t actual = transfer->length - residue;
    if (code == 13 && transfer->type == USB_CONTROL &&
        index != endpoint->last) {
        endpoint->short_packet = true;
        endpoint->actual = actual;
        return AETHER_OK;
    }
    /* A short packet ends a bulk TD early: the controller goes on to the next
     * TD, and the residue is only this TRB's. */
    if (code == 13 && transfer->type != USB_CONTROL && index != endpoint->last)
        actual = short_actual(transfer, position, residue);
    if (code == 1 && index != endpoint->last)
        return AETHER_FAULT;
    if (endpoint->short_packet)
        actual = endpoint->actual;
    int result = code == 1 || code == 13 ? AETHER_OK
                 : code == 6             ? USB_STALL
                 : code == 3             ? USB_BABBLE
                                         : USB_TRANSACTION_ERROR;
    if (code == 6)
        endpoint->halted = true;
    if (code == 3 || code == 4 || code == 36) {
        struct xhci_device *device = xhci->devices[slot];
        size_t offset = (size_t)id * xhci->context_size;
        int synced = usb_dma_sync(&xhci->host, &device->contexts, offset,
                                  xhci->context_size, AETHER_DMA_FROM_DEVICE);
        if (synced != AETHER_OK)
            return synced;
        endpoint->halted = (output_context(xhci, device, id)[0] & 7U) == 2U;
    }
    if (result == AETHER_OK && actual != transfer->length &&
        (transfer->flags & USB_SHORT_OK) == 0)
        result = AETHER_FAULT;
    if (transfer->length != 0) {
        int synced =
            usb_dma_sync(&xhci->host, transfer->buffer, transfer->offset,
                         transfer->length, AETHER_DMA_FROM_DEVICE);
        if (synced != AETHER_OK)
            result = synced;
    }
    finish(xhci, endpoint, result, result == AETHER_OK ? actual : 0);
    return AETHER_OK;
}

static int poll_events(struct xhci *xhci, int64_t now) {
    if (xhci->core.memory == 0)
        return AETHER_INVALID;
    int result = usb_dma_sync(&xhci->host, &xhci->core, 8192, 4096,
                              AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return result;
    struct xhci_trb event;
    unsigned int count = 0;
    while (count < XHCI_RING_TRBS &&
           xhci_event_read((void *)(xhci->core.mapping + 8192),
                           &xhci->event_index, &xhci->event_cycle, &event)) {
        ++count;
        uint32_t type = XHCI_TRB_TYPE(event.control);
        if (type == 33) {
            if (!xhci->command_pending ||
                event.parameter != xhci->command_pointer)
                return AETHER_FAULT;
            xhci->command_pending = false;
            xhci->command_code = (uint8_t)(event.status >> 24);
            xhci->command_slot = (uint8_t)(event.control >> 24);
            (void)xhci_ring_retire(&xhci->commands, 1);
        } else if (type == 32) {
            result = transfer_event(xhci, &event);
            if (result != AETHER_OK)
                return result;
        } else if (type == 37) {
            return AETHER_FAULT;
        }
    }
    if (count != 0)
        xhci_write64(
            xhci, xhci->runtime + 0x38,
            (xhci->core.address + 8192U + (uint64_t)xhci->event_index * 16U) |
                8U);
    if (now < xhci->health_at)
        return AETHER_OK;
    xhci->health_at = now + INT64_C(1000000);
    uint32_t status = xhci_read(xhci, xhci->operational + OP_STATUS);
    return status == UINT32_MAX || (status & ((1U << 2) | (1U << 12))) != 0
               ? AETHER_FAULT
               : AETHER_OK;
}

static int poll(struct usb_host *host) {
    struct xhci *xhci = host->state;
    if (xhci->failure != AETHER_OK)
        return AETHER_CLOSED;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    int result = poll_events(xhci, now);
    if (result != AETHER_OK) {
        (void)fail_controller(xhci, "event ring or controller status", result);
        return result;
    }
    if (xhci->pending == 0 || now < xhci->deadline)
        return AETHER_OK;
    xhci->deadline = INT64_MAX;
    for (unsigned int slot_index = 1; slot_index <= xhci->slots; ++slot_index) {
        uint8_t slot = (uint8_t)slot_index;
        if (xhci->devices[slot] == NULL)
            continue;
        for (uint8_t id = 1; id < 32; ++id) {
            struct xhci_endpoint *endpoint = xhci->devices[slot]->endpoints[id];
            if (endpoint == NULL || endpoint->transfer == NULL)
                continue;
            if (now >= endpoint->deadline) {
                result = cancel_status(host, slot, endpoint->transfer,
                                       AETHER_TIMED_OUT);
                if (result != AETHER_OK) {
                    (void)fail_controller(xhci, "cancel transfer", result);
                    return result;
                }
            }
            if (endpoint->transfer != NULL &&
                endpoint->deadline < xhci->deadline)
                xhci->deadline = endpoint->deadline;
        }
    }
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

static int extended_capabilities(struct xhci *xhci, uint32_t capabilities) {
    uint32_t offset = (capabilities >> 16) * 4U;
    for (unsigned int step = 0; offset != 0 && step < 256; ++step) {
        if (offset > xhci->register_size - 16U)
            return AETHER_INVALID;
        uint32_t header = xhci_read(xhci, offset);
        uint8_t id = (uint8_t)header;
        if (id == 1) {
            xhci_write(xhci, offset, header | 1U << 24);
            int result = wait_bits(xhci, offset, 1U << 16, 0);
            /* Firmware that never lets go loses the controller anyway, as on
             * Linux: otherwise USB stays dead. */
            if (result == AETHER_TIMED_OUT) {
                xhci_write(xhci, offset,
                           (xhci_read(xhci, offset) & ~(1U << 16)) | 1U << 24);
                xhci->forced_handoff = true;
            } else if (result != AETHER_OK) {
                return result;
            }
            xhci_write(xhci, offset + 4U, 0xe0000000U);
        } else if (id == 2) {
            uint32_t ports = xhci_read(xhci, offset + 8U);
            unsigned int first = (uint8_t)ports;
            unsigned int end = first + (uint8_t)(ports >> 8);
            /* Ranges past MaxPorts are firmware bugs: keep the ports that
             * exist. */
            if (end > (unsigned int)xhci->host.ports + 1U)
                end = (unsigned int)xhci->host.ports + 1U;
            for (unsigned int port = first == 0 ? end : first; port < end;
                 ++port) {
                xhci->port_major[port] = (uint8_t)(header >> 24);
                xhci->slot_type[port] =
                    (uint8_t)(xhci_read(xhci, offset + 12U) & 31U);
            }
        }
        uint32_t next = (header >> 8) & 0xffU;
        if (next == 0)
            return AETHER_OK;
        offset += next * 4U;
    }
    return offset == 0 ? AETHER_OK : AETHER_LIMIT;
}

int xhci_start(struct xhci *xhci) {
    xhci->host.ops = &operations;
    xhci->host.state = xhci;
    xhci->step = "capabilities";
    uint32_t version = xhci_read(xhci, 0);
    xhci->operational = version & 0xffU;
    uint32_t parameters = xhci_read(xhci, 4);
    uint32_t capabilities = xhci_read(xhci, 0x10);
    xhci->host.dma_limit = (capabilities & 1U) != 0 ? UINT64_MAX : UINT32_MAX;
    xhci->runtime = xhci_read(xhci, 0x18) & ~31U;
    xhci->doorbells = xhci_read(xhci, 0x14) & ~3U;
    xhci->slots = (uint8_t)parameters;
    xhci->host.ports = (uint8_t)(parameters >> 24);
    xhci->context_size = (capabilities & 4U) != 0 ? 64 : 32;
    if ((version >> 16) < 0x100 || xhci->operational < 0x20 ||
        xhci->slots == 0 || xhci->host.ports == 0 ||
        xhci->operational + OP_PORTS + (uint32_t)xhci->host.ports * 16U >
            xhci->register_size ||
        xhci->runtime > xhci->register_size - 0x40U ||
        xhci->doorbells >
            xhci->register_size - ((uint32_t)xhci->slots + 1U) * 4U)
        return AETHER_NOT_SUPPORTED;
    xhci->devices = ucalloc((size_t)xhci->slots + 1U, sizeof(*xhci->devices));
    xhci->port_major = ucalloc((size_t)xhci->host.ports + 1U, 1);
    xhci->slot_type = ucalloc((size_t)xhci->host.ports + 1U, 1);
    if (xhci->devices == NULL || xhci->port_major == NULL ||
        xhci->slot_type == NULL)
        return AETHER_NO_MEMORY;
    xhci->step = "BIOS handoff";
    int result = extended_capabilities(xhci, capabilities);
    if (result != AETHER_OK)
        return result;
    xhci->step = "halt";
    result = halt(xhci);
    if (result != AETHER_OK)
        return result;
    xhci->step = "reset";
    xhci_write(xhci, xhci->operational + OP_COMMAND, 2);
    /* Intel controllers can hang if touched within 1 ms of a reset (Linux). */
    wait_ns(INT64_C(1000000));
    result = wait_bits_for(xhci, xhci->operational + OP_COMMAND, 2, 0,
                           RESET_TIMEOUT_NS);
    if (result == AETHER_OK)
        result = wait_bits_for(xhci, xhci->operational + OP_STATUS, 1U << 11, 0,
                               RESET_TIMEOUT_NS);
    if (result != AETHER_OK ||
        (xhci_read(xhci, xhci->operational + OP_PAGESIZE) & 1U) == 0)
        return result != AETHER_OK ? result : AETHER_NOT_SUPPORTED;
    xhci->step = "memory";
    result = usb_dma_create(&xhci->host, 16384, &xhci->core);
    if (result != AETHER_OK)
        return result;
    if ((capabilities & 1U) == 0 && xhci->core.address > UINT32_MAX - 16384U)
        return AETHER_NOT_SUPPORTED;
    uint32_t scratch = xhci_read(xhci, 8);
    xhci->scratch_count =
        (uint16_t)(((scratch >> 27) & 31U) | ((scratch >> 21) & 31U) << 5);
    if (xhci->scratch_count != 0) {
        xhci->scratch_pages =
            ucalloc(xhci->scratch_count, sizeof(struct usb_dma));
        if (xhci->scratch_pages == NULL)
            return AETHER_NO_MEMORY;
        result = usb_dma_create(&xhci->host, (size_t)xhci->scratch_count * 8U,
                                &xhci->scratch_array);
        if (result != AETHER_OK)
            return result;
        for (size_t i = 0; i < xhci->scratch_count; ++i) {
            result = usb_dma_create(&xhci->host, 4096, &xhci->scratch_pages[i]);
            if (result != AETHER_OK)
                return result;
            ((uint64_t *)xhci->scratch_array.mapping)[i] =
                xhci->scratch_pages[i].address;
        }
        ((uint64_t *)xhci->core.mapping)[0] = xhci->scratch_array.address;
        result = usb_dma_sync(&xhci->host, &xhci->scratch_array, 0,
                              xhci->scratch_array.size, AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;
    }
    xhci_ring_init(&xhci->commands, (void *)(xhci->core.mapping + 4096),
                   xhci->core.address + 4096);
    uint64_t *erst = (void *)(xhci->core.mapping + 12288);
    erst[0] = xhci->core.address + 8192;
    erst[1] = XHCI_RING_TRBS;
    xhci->event_cycle = 1;
    result = usb_dma_sync(&xhci->host, &xhci->core, 0, 16384,
                          AETHER_DMA_BIDIRECTIONAL);
    if (result != AETHER_OK)
        return result;
    xhci_write64(xhci, xhci->operational + OP_DCBAAP, xhci->core.address);
    xhci_write64(xhci, xhci->operational + OP_CRCR,
                 xhci->core.address + 4096U + 1U);
    xhci_write(xhci, xhci->operational + OP_CONFIG, xhci->slots);
    xhci_write(xhci, xhci->runtime + 0x28, 1);
    xhci_write64(xhci, xhci->runtime + 0x30, xhci->core.address + 12288U);
    xhci_write64(xhci, xhci->runtime + 0x38, xhci->core.address + 8192U);
    xhci_write(xhci, xhci->runtime + 0x20, 1);
    for (uint32_t port = 0; port < xhci->host.ports; ++port) {
        uint32_t offset = xhci->operational + OP_PORTS + port * 16U;
        xhci_write(xhci, offset, (xhci_read(xhci, offset) & PORT_RW) | 1U << 9);
    }
    xhci->step = "run";
    xhci_write(xhci, xhci->operational + OP_COMMAND, 1);
    xhci->halted = false;
    return wait_bits(xhci, xhci->operational + OP_STATUS, 1, 0);
}

int xhci_stop(struct xhci *xhci) {
    if (xhci->registers != NULL && xhci->operational != 0 && !xhci->halted) {
        int result = halt(xhci);
        if (result != AETHER_OK)
            return result;
    }
    if (xhci->devices != NULL)
        for (unsigned int slot = 1; slot <= xhci->slots; ++slot)
            if (xhci->devices[slot] != NULL)
                (void)release_device(&xhci->host, (uint8_t)slot);
    ufree(xhci->devices);
    ufree(xhci->port_major);
    ufree(xhci->slot_type);
    xhci->devices = NULL;
    xhci->port_major = NULL;
    xhci->slot_type = NULL;
    if (xhci->scratch_pages != NULL)
        for (size_t i = 0; i < xhci->scratch_count; ++i)
            usb_dma_destroy(&xhci->scratch_pages[i]);
    ufree(xhci->scratch_pages);
    xhci->scratch_pages = NULL;
    usb_dma_destroy(&xhci->scratch_array);
    usb_dma_destroy(&xhci->core);
    if (xhci->mapping != 0)
        (void)aether_unmap(0, xhci->mapping, xhci->mapping_size);
    if (xhci->host.device != 0)
        (void)aether_destroy_handle(xhci->host.device);
    xhci->mapping = 0;
    xhci->host.device = 0;
    return AETHER_OK;
}
