#include "ring.h"
#include <aether/string.h>
#include <stdatomic.h>

_Static_assert(sizeof(struct xhci_trb) == 16, "xHCI TRB size");

void xhci_ring_init(struct xhci_ring *ring, void *mapping, uint64_t address) {
    memset(mapping, 0, 4096);
    *ring = (struct xhci_ring){.trbs = mapping, .address = address, .cycle = 1};
    ring->trbs[XHCI_RING_TRBS - 1U] = (struct xhci_trb){
        .parameter = address, .control = XHCI_TRB_LINK | XHCI_TRB_TOGGLE};
}

int xhci_ring_begin(struct xhci_ring *ring, uint16_t count,
                    struct xhci_ring_batch *batch) {
    if (ring == NULL || batch == NULL || count == 0 || count >= XHCI_RING_TRBS)
        return AETHER_INVALID;
    if (count > XHCI_RING_TRBS - 1U - ring->used)
        return AETHER_BUSY;
    *batch = (struct xhci_ring_batch){
        .first = ring->enqueue, .count = count, .cycle = ring->cycle};
    return AETHER_OK;
}

int xhci_ring_append(struct xhci_ring *ring, struct xhci_ring_batch *batch,
                     struct xhci_trb trb) {
    if (batch->written == batch->count)
        return AETHER_LIMIT;
    trb.control = (trb.control & ~XHCI_TRB_CYCLE) | ring->cycle;
    if (batch->written == 0)
        trb.control ^= XHCI_TRB_CYCLE;
    ring->trbs[ring->enqueue] = trb;
    ++ring->enqueue;
    ++batch->written;
    ++ring->used;
    if (ring->enqueue == XHCI_RING_TRBS - 1U) {
        ring->trbs[ring->enqueue].control =
            XHCI_TRB_LINK | XHCI_TRB_TOGGLE | ring->cycle | (trb.control & 16U);
        ring->enqueue = 0;
        ring->cycle ^= 1U;
    }
    return AETHER_OK;
}

int xhci_ring_publish(struct xhci_ring *ring,
                      const struct xhci_ring_batch *batch) {
    if (batch->written != batch->count)
        return AETHER_INVALID;
    atomic_thread_fence(memory_order_release);
    volatile struct xhci_trb *first = &ring->trbs[batch->first];
    first->control = (first->control & ~XHCI_TRB_CYCLE) | batch->cycle;
    atomic_thread_fence(memory_order_seq_cst);
    return AETHER_OK;
}

int xhci_ring_retire(struct xhci_ring *ring, uint16_t count) {
    if (count == 0 || count > ring->used)
        return AETHER_INVALID;
    ring->used = (uint16_t)(ring->used - count);
    return AETHER_OK;
}

int xhci_ring_index(const struct xhci_ring *ring, uint64_t address) {
    if (address < ring->address || (address - ring->address) % 16U != 0 ||
        address - ring->address >= (XHCI_RING_TRBS - 1U) * 16U)
        return AETHER_INVALID;
    return (int)((address - ring->address) / 16U);
}

bool xhci_event_read(const volatile struct xhci_trb *trbs, uint16_t *index,
                     uint8_t *cycle, struct xhci_trb *event) {
    if (*index >= XHCI_RING_TRBS)
        return false;
    uint32_t control = trbs[*index].control;
    if ((control & XHCI_TRB_CYCLE) != *cycle)
        return false;
    atomic_thread_fence(memory_order_acquire);
    *event = (struct xhci_trb){.parameter = trbs[*index].parameter,
                               .status = trbs[*index].status,
                               .control = control};
    ++*index;
    if (*index == XHCI_RING_TRBS) {
        *index = 0;
        *cycle ^= 1U;
    }
    return true;
}
