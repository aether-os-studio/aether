#ifndef AETHER_XHCI_RING_H
#define AETHER_XHCI_RING_H

#include <aether/usb.h>

#define XHCI_RING_TRBS 256U
#define XHCI_TRB_CYCLE 1U
#define XHCI_TRB_TOGGLE 2U
#define XHCI_TRB_LINK (6U << 10)
#define XHCI_TRB_TYPE(control) (((control) >> 10) & 63U)

struct xhci_trb {
    uint64_t parameter;
    uint32_t status, control;
};

struct xhci_ring {
    struct xhci_trb *trbs;
    uint64_t address;
    uint16_t enqueue, used;
    uint8_t cycle;
};

struct xhci_ring_batch {
    uint16_t first, count, written;
    uint8_t cycle;
};

void xhci_ring_init(struct xhci_ring *ring, void *mapping, uint64_t address);
int xhci_ring_begin(struct xhci_ring *ring, uint16_t count,
                    struct xhci_ring_batch *batch);
int xhci_ring_append(struct xhci_ring *ring, struct xhci_ring_batch *batch,
                     struct xhci_trb trb);
int xhci_ring_publish(struct xhci_ring *ring,
                      const struct xhci_ring_batch *batch);
int xhci_ring_retire(struct xhci_ring *ring, uint16_t count);
int xhci_ring_index(const struct xhci_ring *ring, uint64_t address);
bool xhci_event_read(const volatile struct xhci_trb *trbs, uint16_t *index,
                     uint8_t *cycle, struct xhci_trb *event);

#endif
