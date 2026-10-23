#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/usb/controllers/xhci/controller.c"

static struct xhci *running;
static int64_t now;
static int completed_status, sync_status;
static unsigned int completions;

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
    events[running->event_index] =
        (struct xhci_trb){.parameter = running->command_pointer,
                          .status = 1U << 24,
                          .control = 33U << 10 | running->event_cycle};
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
    uint32_t registers[256] = {0};
    struct xhci_endpoint endpoint = {.type = USB_BULK, .packet = 512};
    struct xhci_endpoint *endpoints[32] = {[3] = &endpoint};
    struct xhci_device device = {.endpoints = endpoints};
    struct xhci_device *devices[2] = {NULL, &device};
    struct xhci xhci = {.registers = (void *)registers,
                        .devices = devices,
                        .slots = 1,
                        .runtime = 64,
                        .doorbells = 128,
                        .event_cycle = 1};
    xhci.host.state = &xhci;
    running = &xhci;
    assert(usb_dma_create(&xhci.host, 16384, &xhci.core) == AETHER_OK);
    assert(usb_dma_create(&xhci.host, 4096, &endpoint.dma) == AETHER_OK);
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
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    assert(cancel(&xhci.host, 1, &transfer) == AETHER_OK);
    assert(xhci.pending == 0 && completed_status == AETHER_INTERRUPTED);
    assert(submit(&xhci.host, 1, &transfer) == AETHER_OK);
    now = xhci.deadline - 1;
    assert(poll(&xhci.host) == AETHER_OK && xhci.pending == 1);
    ++now;
    assert(poll(&xhci.host) == AETHER_OK && xhci.pending == 0);
    assert(completed_status == AETHER_TIMED_OUT);
    sync_status = AETHER_FAULT;
    assert(submit(&xhci.host, 1, &transfer) == AETHER_FAULT);
    assert(xhci.pending == 0 && endpoint.ring.used == 0);
    sync_status = AETHER_OK;
    registers[OP_STATUS / 4] = 1U | 1U << 2;
    assert(poll(&xhci.host) == AETHER_OK);
    now = xhci.health_at;
    assert(poll(&xhci.host) == AETHER_FAULT && xhci.failed);
    usb_dma_destroy(&endpoint.dma);
    usb_dma_destroy(&xhci.core);
    puts("xhci controller: DMA boundaries, multi-TRB wrap, completion, cancel, "
         "deadlines, sync failure and health polling passed");
}
