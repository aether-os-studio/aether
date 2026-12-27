#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <usb/controllers/xhci/ring.h>

static struct xhci_trb trbs[XHCI_RING_TRBS];

int main(void) {
    struct xhci_ring ring;
    xhci_ring_init(&ring, trbs, 0x10000);
    assert(xhci_ring_index(&ring, 0xffff) == AETHER_INVALID);
    assert(xhci_ring_index(&ring, 0x10001) == AETHER_INVALID);
    assert(xhci_ring_index(&ring, 0x10ff0) == AETHER_INVALID);
    assert(xhci_ring_index(&ring, 0x10010) == 1);
    for (unsigned int round = 0; round < 1000; ++round) {
        struct xhci_ring_batch batch;
        uint16_t first = ring.enqueue;
        uint8_t cycle = ring.cycle;
        assert(xhci_ring_begin(&ring, 7, &batch) == 0);
        for (unsigned int i = 0; i < 7; ++i) {
            assert(
                xhci_ring_append(&ring, &batch,
                                 (struct xhci_trb){.parameter = round * 7U + i,
                                                   .control = 1U << 10}) == 0);
            assert((trbs[first].control & 1U) != cycle);
        }
        assert(xhci_ring_append(&ring, &batch, (struct xhci_trb){0}) ==
               AETHER_LIMIT);
        assert(xhci_ring_publish(&ring, &batch) == 0);
        assert((trbs[first].control & 1U) == cycle);
        assert(xhci_ring_retire(&ring, 7) == 0);
        assert(xhci_ring_retire(&ring, 1) == AETHER_INVALID);
    }
    struct xhci_ring_batch batch;
    assert(xhci_ring_begin(&ring, 255, &batch) == 0);
    for (unsigned int i = 0; i < 255; ++i)
        assert(xhci_ring_append(&ring, &batch, (struct xhci_trb){0}) == 0);
    assert(xhci_ring_publish(&ring, &batch) == 0);
    uint16_t enqueue = ring.enqueue;
    assert(xhci_ring_begin(&ring, 1, &batch) == AETHER_BUSY);
    assert(ring.enqueue == enqueue && ring.used == 255);
    assert(xhci_ring_retire(&ring, 255) == 0);

    memset(trbs, 0, sizeof(trbs));
    uint16_t index = 0;
    uint8_t cycle = 1;
    struct xhci_trb event;
    assert(!xhci_event_read(trbs, &index, &cycle, &event));
    for (unsigned int round = 0; round < 4; ++round) {
        for (unsigned int i = 0; i < XHCI_RING_TRBS; ++i) {
            trbs[i] = (struct xhci_trb){.parameter = round * 256U + i,
                                        .control = (32U << 10) | cycle};
            assert(xhci_event_read(trbs, &index, &cycle, &event));
            assert(event.parameter == round * 256U + i);
        }
        assert(index == 0 && cycle == ((round + 1U) % 2U == 0 ? 1 : 0));
        assert(!xhci_event_read(trbs, &index, &cycle, &event));
    }
    puts("xhci rings: publication, backpressure, link wrap, address bounds and "
         "event cycles passed");
}
