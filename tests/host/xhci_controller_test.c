#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/usb/controllers/xhci/controller.c"

static struct xhci *running;
static int64_t now;
static int completed_status, sync_status;
static unsigned int completions;
static struct xhci_trb stop_event;

void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void ufree(void *pointer) { free(pointer); }
void aether_io_barrier(void) {}
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return now;
}
int aether_yield(void) {
    assert(running->command_pending);
    struct xhci_trb *events = (void *)(running->core.mapping + 8192);
    size_t index = running->event_index;
    uint8_t cycle = running->event_cycle;
    uint32_t code = 1;
    if (stop_event.control != 0) {
        events[index] = stop_event;
        events[index].control |= cycle;
        if (++index == XHCI_RING_TRBS) {
            index = 0;
            cycle ^= 1;
        }
        stop_event = (struct xhci_trb){0};
        code = 19;
    }
    events[index] = (struct xhci_trb){.parameter = running->command_pointer,
                                      .status = code << 24,
                                      .control = 33U << 10 | cycle};
    return AETHER_OK;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t length) {
    (void)space;
    (void)address;
    (void)length;
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    (void)handle;
    return AETHER_OK;
}
int usb_dma_create(struct usb_host *host, size_t size, struct usb_dma *dma) {
    (void)host;
    void *memory = calloc(1, size);
    *dma = (struct usb_dma){.memory = 1,
                            .mapping = (uintptr_t)memory,
                            .address = (uintptr_t)memory,
                            .size = size};
    return memory != NULL ? AETHER_OK : AETHER_NO_MEMORY;
}
void usb_dma_destroy(struct usb_dma *dma) {
    free((void *)dma->mapping);
    *dma = (struct usb_dma){0};
}
int usb_dma_sync(struct usb_host *host, struct usb_dma *dma, size_t offset,
                 size_t length, uint32_t direction) {
    (void)host;
    (void)direction;
    assert(offset <= dma->size && length <= dma->size - offset);
    return sync_status;
}
static void completed(struct usb_transfer *transfer, int status) {
    assert(running->pending == 0);
    assert(transfer->actual <= transfer->length);
    completed_status = status;
    ++completions;
}

int main(void) {
    uint32_t registers[512] = {0};
    struct xhci_endpoint endpoint = {.type = USB_BULK, .packet = 512};
    struct xhci_endpoint ep0 = {.type = USB_CONTROL, .packet = 64};
    struct xhci_endpoint *endpoints[32] = {[1] = &ep0, [3] = &endpoint};
    struct xhci_device device = {.endpoints = endpoints};
    struct xhci_device *devices[2] = {NULL, &device};
    struct xhci xhci = {.registers = (void *)registers,
                        .devices = devices,
                        .slots = 1,
                        .runtime = 64,
                        .doorbells = 128,
                        .event_cycle = 1};
    xhci.host.state = &xhci;
    uint8_t port_major[] = {0, 3};
    xhci.port_major = port_major;
    xhci.host.ports = 1;
    uint32_t *portsc = &registers[OP_PORTS / 4U];
    struct usb_port_status port;
    const uint32_t fault_states[] = {6U << 5, 10U << 5, 1U << 24};
    for (size_t i = 0; i < 3; ++i) {
        *portsc = fault_states[i];
        assert(port_status(&xhci.host, 1, &port) == AETHER_OK &&
               !port.connected && port.needs_warm_reset);
        assert(port_reset(&xhci.host, 1) == AETHER_OK && *portsc == (1U << 31));
    }
    *portsc = 5U << 5; /* RxDetect on an empty port. */
    assert(port_status(&xhci.host, 1, &port) == AETHER_OK &&
           !port.needs_warm_reset);
    assert(port_reset(&xhci.host, 1) == AETHER_CLOSED);
    port_major[1] = 2;
    *portsc = 6U << 5;
    assert(port_status(&xhci.host, 1, &port) == AETHER_OK &&
           !port.needs_warm_reset);
    running = &xhci;
    xhci.context_size = 32;
    assert(usb_dma_create(&xhci.host, 8192, &device.contexts) == AETHER_OK);
    assert(usb_dma_create(&xhci.host, 16384, &xhci.core) == AETHER_OK);
    assert(usb_dma_create(&xhci.host, 4096, &endpoint.dma) == AETHER_OK);
    assert(usb_dma_create(&xhci.host, 4096, &ep0.dma) == AETHER_OK);
    xhci_ring_init(&ep0.ring, (void *)ep0.dma.mapping, 0x40000);
    xhci_ring_init(&endpoint.ring, (void *)endpoint.dma.mapping, 0x10000);
    xhci_ring_init(&xhci.commands, (void *)(xhci.core.mapping + 4096), 0x20000);
    struct usb_dma buffer = {.memory = 1, .size = USB_MAX_TRANSFER};
    struct usb_transfer transfer = {.buffer = &buffer,
                                    .type = USB_BULK,
                                    .endpoint = 0x81,
                                    .timeout_ms = 10,
                                    .complete = completed};
    for (unsigned int round = 0; round < 1000; ++round) {
        buffer.address = 0x30000U + round * 67U % 65536U;
        transfer.length = round % 2 == 0 ? USB_MAX_TRANSFER : 65536;
        assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
        assert(xhci.pending == 1 && endpoint.ring.used == endpoint.trbs);
        assert(submit(&xhci.host, 1, &transfer) == AETHER_BUSY);
        uint64_t address = buffer.address;
        uint32_t remaining = transfer.length;
        for (uint16_t i = 0; i < endpoint.trbs; ++i) {
            const struct xhci_trb *trb =
                &endpoint.ring
                     .trbs[(endpoint.first + i) % (XHCI_RING_TRBS - 1U)];
            uint32_t length = trb->status & 0x1ffffU;
            assert(trb->parameter == address && length <= remaining);
            assert((address & 65535U) + length <= 65536U);
            assert((i + 1U == endpoint.trbs) ==
                   ((trb->control & TRB_IOC) != 0));
            address += length;
            remaining -= length;
        }
        assert(remaining == 0);
        struct xhci_trb event = {.parameter = endpoint.ring.address +
                                              (uint64_t)endpoint.last * 16U,
                                 .status = 1U << 24,
                                 .control = 1U << 24 | 3U << 16};
        assert(transfer_event(&xhci, &event) == AETHER_OK);
        assert(xhci.pending == 0 && endpoint.ring.used == 0);
        assert(completed_status == AETHER_OK &&
               transfer.actual == transfer.length);
    }
    assert(completions == 1000);
    /* Setup, data and status are three TDs: no chain across stages, and only
     * the status TRB interrupts. */
    struct usb_transfer control = {
        .buffer = &buffer,
        .type = USB_CONTROL,
        .length = 8192,
        .timeout_ms = 10,
        .flags = USB_SHORT_OK,
        .setup = {.request_type = USB_DIR_IN, .request = 6, .length = 8192},
        .complete = completed};
    buffer.address = 0x3f000;
    assert(submit(&xhci.host, 1, &control) == AETHER_OK && ep0.trbs == 4);
    const struct xhci_trb *trbs = ep0.ring.trbs + ep0.first;
    assert(XHCI_TRB_TYPE(trbs[0].control) == 2 &&
           (trbs[0].control & (TRB_CHAIN | TRB_IOC)) == 0);
    assert(XHCI_TRB_TYPE(trbs[1].control) == 3 &&
           (trbs[1].control & (TRB_CHAIN | TRB_IOC)) == TRB_CHAIN);
    assert(XHCI_TRB_TYPE(trbs[2].control) == 1 &&
           (trbs[2].control & (TRB_CHAIN | TRB_IOC)) == 0);
    assert(XHCI_TRB_TYPE(trbs[3].control) == 4 &&
           (trbs[3].control & (TRB_CHAIN | TRB_IOC)) == TRB_IOC);
    assert(cancel(&xhci.host, 1, &control) == AETHER_OK);
    /* Short in the first of two TRBs: the TD ends there, and the event some
     * controllers then send for its last TRB is not taken for the next TD. */
    buffer.address = 0x3f000;
    transfer.length = 8192;
    transfer.flags = USB_SHORT_OK;
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK && endpoint.trbs == 2);
    uint16_t stale = endpoint.last;
    struct xhci_trb short_event = {.parameter = endpoint.ring.address +
                                                (uint64_t)endpoint.first * 16U,
                                   .status = 13U << 24 | 1000U,
                                   .control = 1U << 24 | 3U << 16};
    assert(transfer_event(&xhci, &short_event) == AETHER_OK);
    assert(completed_status == AETHER_OK && transfer.actual == 4096 - 1000);
    transfer.length = 512;
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    struct xhci_trb spurious = {.parameter = endpoint.ring.address +
                                             (uint64_t)stale * 16U,
                                .status = 1U << 24,
                                .control = 1U << 24 | 3U << 16};
    assert(transfer_event(&xhci, &spurious) == AETHER_OK && xhci.pending == 1);
    assert(cancel(&xhci.host, 1, &transfer) == AETHER_OK);
    transfer.flags = 0;
    completions = 1000;
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    assert(cancel(&xhci.host, 1, &transfer) == AETHER_OK);
    assert(xhci.pending == 0 && completed_status == AETHER_INTERRUPTED);
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    struct xhci_trb stopped = {.parameter = endpoint.ring.address +
                                            (XHCI_RING_TRBS - 1U) * 16U,
                               .status = 27U << 24 | 0xffffffU,
                               .control = 1U << 24 | 3U << 16};
    assert(transfer_event(&xhci, &stopped) == AETHER_OK && xhci.pending == 1);
    struct xhci_trb transaction = {.parameter = endpoint.ring.address +
                                                endpoint.first * 16U,
                                   .status = 4U << 24,
                                   .control = 1U << 24 | 3U << 16};
    output_context(&xhci, &device, 3)[0] = 2;
    assert(transfer_event(&xhci, &transaction) == AETHER_OK &&
           completed_status == USB_TRANSACTION_ERROR && endpoint.halted);
    assert(clear_halt(&xhci.host, 1, 0x81) == AETHER_OK && !endpoint.halted);
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    now = xhci.deadline - 1;
    assert(poll(&xhci.host) == AETHER_OK && xhci.pending == 1);
    ++now;
    assert(poll(&xhci.host) == AETHER_OK && xhci.pending == 0);
    assert(completed_status == AETHER_TIMED_OUT);
    /* The transfer stalls after we begin stopping it, so the controller
     * rejects Stop Endpoint on the now Halted endpoint. */
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    stop_event = (struct xhci_trb){.parameter = endpoint.ring.address +
                                                (uint64_t)endpoint.last * 16U,
                                   .status = 6U << 24,
                                   .control = 1U << 24 | 3U << 16 | 32U << 10};
    unsigned int before = completions;
    now = xhci.deadline;
    assert(poll(&xhci.host) == AETHER_OK);
    assert(completions == before + 1 && completed_status == USB_STALL &&
           xhci.pending == 0 && endpoint.halted);
    assert(clear_halt(&xhci.host, 1, 0x81) == AETHER_OK);
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    assert(cancel(&xhci.host, 1, &transfer) == AETHER_OK);
    sync_status = AETHER_FAULT;
    assert(submit(&xhci.host, 1, &transfer) == AETHER_FAULT);
    assert(xhci.pending == 0 && endpoint.ring.used == 0);
    sync_status = AETHER_OK;
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    registers[OP_STATUS / 4] = 1U | 1U << 2;
    assert(poll(&xhci.host) == AETHER_OK);
    now = xhci.health_at;
    assert(poll(&xhci.host) == AETHER_FAULT && xhci.failure == AETHER_FAULT);
    assert(xhci.halted && xhci.pending == 1);
    assert(cancel(&xhci.host, 1, &transfer) == AETHER_OK);
    assert(xhci.pending == 0 && completed_status == AETHER_CLOSED);
    usb_dma_destroy(&endpoint.dma);
    usb_dma_destroy(&device.contexts);
    usb_dma_destroy(&ep0.dma);
    usb_dma_destroy(&xhci.core);
    puts("xhci controller: DMA boundaries, multi-TRB wrap, completion, cancel, "
         "deadlines, sync failure and health polling passed");
}
