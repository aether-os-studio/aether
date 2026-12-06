#ifndef AETHER_XHCI_H
#define AETHER_XHCI_H

#include "ring.h"
#include <aether/device.h>
#include <aether/io.h>

struct xhci_endpoint {
    struct usb_dma dma;
    struct xhci_ring ring;
    struct usb_transfer *transfer;
    int64_t deadline;
    uint16_t trbs, first, last, packet;
    uint8_t type;
    bool halted, short_packet;
    uint32_t actual;
};

struct xhci_device {
    struct usb_dma contexts;
    struct xhci_endpoint **endpoints;
    uint8_t port;
};

struct xhci {
    struct usb_host host;
    uintptr_t mapping;
    size_t mapping_size, register_size;
    volatile uint8_t *registers;
    uint32_t operational, runtime, doorbells;
    uint8_t slots, context_size;
    uint8_t *port_major, *slot_type;
    struct usb_dma core, scratch_array, *scratch_pages;
    uint16_t scratch_count;
    struct xhci_ring commands;
    uint16_t event_index;
    uint8_t event_cycle, command_slot, command_code;
    uint64_t command_pointer;
    int64_t deadline, health_at;
    uint32_t pending;
    bool command_pending, halted, forced_handoff;
    int failure;
    struct xhci_device **devices;
    /* Startup step or the first fatal error during operation. */
    const char *step;
};

static inline uint32_t xhci_read(struct xhci *xhci, uint32_t offset) {
    uint32_t value = *(volatile uint32_t *)(xhci->registers + offset);
    aether_io_barrier();
    return value;
}

static inline void xhci_write(struct xhci *xhci, uint32_t offset,
                              uint32_t value) {
    aether_io_barrier();
    *(volatile uint32_t *)(xhci->registers + offset) = value;
    aether_io_barrier();
}

static inline void xhci_write64(struct xhci *xhci, uint32_t offset,
                                uint64_t value) {
    xhci_write(xhci, offset, (uint32_t)value);
    xhci_write(xhci, offset + 4U, (uint32_t)(value >> 32));
}

int xhci_pci_open(struct xhci *xhci, aether_handle_t authority,
                  const struct aether_device_info *info);
int xhci_start(struct xhci *xhci);
int xhci_stop(struct xhci *xhci);

#endif
