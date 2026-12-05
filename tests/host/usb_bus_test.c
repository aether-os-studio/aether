#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <aether/syscall.h>
#include <aether/usb-bus.h>

extern size_t usb_test_allocations;
extern int usb_test_fail_after;

static struct usb_port_status ports[3];
static struct usb_transfer *pending[3];
static unsigned int attached, detached, released, allocated;
static uint64_t last_id;
static bool malformed, stalled, reset_fails, address_fails;
static int poll_result;
static int64_t now;
static unsigned int errors;

int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length) {
    assert(message != NULL && length != 0 && message[length - 1] != '\n');
    if (level == AETHER_LOG_ERROR)
        ++errors;
    return AETHER_OK;
}

static const uint8_t identity[] = {18,   1,    0,    2, 0, 0, 0, 64, 0x34,
                                   0x12, 0x78, 0x56, 0, 1, 0, 0, 0,  1};
static const uint8_t configuration[] = {
    9,    2, 32, 0, 1,    1, 0, 0x80, 50, 9, 4, 0,    0, 2, 8, 6,
    0x50, 0, 7,  5, 0x81, 2, 0, 2,    0,  7, 5, 0x02, 2, 0, 2, 0};

int usb_dma_create(struct usb_host *host, size_t size, struct usb_dma *buffer) {
    (void)host;
    void *memory = calloc(1, size);
    assert(memory != NULL);
    *buffer = (struct usb_dma){
        .memory = 1, .mapping = (uintptr_t)memory, .size = size};
    ++allocated;
    return 0;
}
void usb_dma_destroy(struct usb_dma *buffer) {
    if (buffer->memory != 0) {
        free((void *)buffer->mapping);
        --allocated;
    }
    *buffer = (struct usb_dma){0};
}
static int port_status(struct usb_host *host, uint8_t port,
                       struct usb_port_status *status) {
    (void)host;
    assert(port > 0 && port < 3);
    *status = ports[port];
    ports[port].changed = false;
    return 0;
}
static int port_reset(struct usb_host *host, uint8_t port) {
    (void)host;
    ports[port].enabled = !reset_fails;
    return reset_fails ? AETHER_FAULT : 0;
}
static int address_device(struct usb_host *host,
                          const struct usb_topology *topology,
                          uint8_t *address) {
    (void)host;
    if (address_fails)
        return AETHER_NO_MEMORY;
    *address = topology->root_port;
    return 0;
}
static int ep0_packet(struct usb_host *host, uint8_t address, uint16_t packet) {
    (void)host;
    (void)address;
    assert(packet == 64);
    return 0;
}
static int configure(struct usb_host *host, uint8_t address,
                     const struct usb_endpoint *endpoints, size_t count) {
    (void)host;
    (void)address;
    assert(count == 2 && endpoints[0].address == 0x81);
    return 0;
}
static int submit(struct usb_host *host, uint8_t address,
                  struct usb_transfer *transfer) {
    (void)host;
    assert(usb_transfer_validate(transfer) == 0);
    assert(address > 0 && address < 3 && pending[address] == NULL);
    pending[address] = transfer;
    return 0;
}
static int cancel(struct usb_host *host, uint8_t address,
                  struct usb_transfer *transfer) {
    (void)host;
    assert(pending[address] == transfer);
    pending[address] = NULL;
    transfer->complete(transfer, AETHER_INTERRUPTED);
    return 0;
}
static int release(struct usb_host *host, uint8_t address) {
    (void)host;
    ++released;
    if (pending[address] != NULL) {
        struct usb_transfer *transfer = pending[address];
        pending[address] = NULL;
        transfer->complete(transfer, AETHER_CLOSED);
    }
    return 0;
}
static int poll(struct usb_host *host) {
    (void)host;
    if (stalled)
        return poll_result;
    for (size_t i = 1; i < 3; ++i) {
        struct usb_transfer *transfer = pending[i];
        if (transfer == NULL)
            continue;
        pending[i] = NULL;
        transfer->actual = 0;
        if (transfer->setup.request == USB_GET_DESCRIPTOR) {
            const uint8_t *source =
                transfer->setup.value >> 8 == USB_DESC_DEVICE ? identity
                                                              : configuration;
            memcpy((void *)transfer->buffer->mapping, source, transfer->length);
            if (malformed && source == configuration)
                ((uint8_t *)transfer->buffer->mapping)[0] = 0;
            transfer->actual = transfer->length;
        } else {
            assert(transfer->setup.request == USB_SET_CONFIGURATION &&
                   transfer->setup.value == 1);
        }
        transfer->complete(transfer, 0);
    }
    return poll_result;
}
static const struct usb_host_ops ops = {.port_status = port_status,
                                        .port_reset = port_reset,
                                        .address = address_device,
                                        .ep0_packet = ep0_packet,
                                        .configure = configure,
                                        .submit = submit,
                                        .cancel = cancel,
                                        .release = release,
                                        .poll = poll};

static unsigned int notice_retries;

static int notice(void *context, struct usb_bus_device *device, bool added) {
    struct usb_bus *bus = context;
    if (added) {
        if (notice_retries != 0) {
            --notice_retries;
            return AETHER_NO_MEMORY;
        }
        ++attached;
        assert(device->id > last_id);
        last_id = device->id;
        assert(usb_bus_find(bus, device->id) == device);
        assert(device->identity.vendor == 0x1234 &&
               device->configuration.endpoint_count == 2);
    } else {
        ++detached;
        assert(pending[device->address] == NULL);
    }
    return AETHER_OK;
}

static void ticks(struct usb_bus *bus, unsigned int count) {
    for (unsigned int i = 0; i < count; ++i) {
        now += 20000000;
        assert(usb_bus_poll(bus, now) == 0);
    }
}

int main(void) {
    struct usb_host host = {.ops = &ops, .ports = 2};
    struct usb_bus bus;
    usb_test_fail_after = 0;
    assert(usb_bus_start(&bus, &host, notice, &bus) == AETHER_NO_MEMORY);
    assert(usb_test_allocations == 0);
    usb_test_fail_after = -1;
    assert(usb_bus_start(&bus, &host, notice, &bus) == 0);
    ports[1] =
        (struct usb_port_status){.connected = true, .speed = USB_SPEED_HIGH};
    ticks(&bus, 5);
    assert(attached == 0 && allocated == 0);
    notice_retries = 2;
    ticks(&bus, 13);
    assert(notice_retries == 0);
    assert(attached == 1 && allocated == 1);
    uint64_t first_id = last_id;
    ports[1].connected = false;
    ticks(&bus, 1);
    assert(detached == 1 && allocated == 0 &&
           usb_bus_find(&bus, first_id) == NULL);

    ports[1].connected = true;
    ticks(&bus, 16);
    assert(attached == 2 && last_id > first_id);
    ports[1].changed = true;
    ticks(&bus, 16);
    assert(attached == 3 && detached == 2);

    ports[2] =
        (struct usb_port_status){.connected = true, .speed = USB_SPEED_HIGH};
    stalled = true;
    ticks(&bus, 10);
    assert(pending[2] != NULL && allocated == 2);
    ports[2].connected = false;
    ticks(&bus, 1);
    assert(pending[2] == NULL && allocated == 1 && detached == 2);
    stalled = false;

    malformed = true;
    ports[2].connected = true;
    ticks(&bus, 16);
    assert(allocated == 1 && attached == 3);
    malformed = false;
    ticks(&bus, 60);
    assert(allocated == 2 && attached == 4);

    ports[2].connected = false;
    ticks(&bus, 1);
    stalled = true;
    ports[2].connected = true;
    unsigned int logged = errors;
    ticks(&bus, 160);
    assert(allocated == 1 && pending[2] == NULL);
    /* One report per connection, however often setup is retried. */
    assert(errors == logged + 1);
    stalled = false;
    reset_fails = true;
    ticks(&bus, 110);
    assert(allocated == 1);
    reset_fails = false;
    address_fails = true;
    ticks(&bus, 110);
    assert(allocated == 1);
    address_fails = false;
    assert(errors == logged + 1);
    ticks(&bus, 60);
    assert(attached == 5);
    /* A port can lose enable without reporting a connection change. */
    ports[2].enabled = false;
    ticks(&bus, 16);
    assert(attached == 6 && detached == 4);
    poll_result = AETHER_FAULT;
    assert(usb_bus_poll(&bus, now) == AETHER_FAULT);
    assert(allocated == 0 && detached == 6 && bus.host == NULL &&
           released >= 8);
    usb_bus_stop(&bus);
    assert(usb_test_allocations == 0);
    puts("usb bus: debounce, enumeration, unplug in flight, generation IDs, "
         "retries, timeouts and host loss passed");
}
