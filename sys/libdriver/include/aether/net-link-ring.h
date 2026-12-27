#ifndef AETHER_NET_LINK_RING_H
#define AETHER_NET_LINK_RING_H

#include <aether/net-link.h>

/* Each peer writes its own mapping. It reads packets and transmit results
 * from the other mapping. A kick covers any number of packets or completions.
 */
#define AETHER_LINK_RING_PACKETS 128U
#define AETHER_LINK_RING_BYTES (512U * 1024U)

struct aether_link_packet {
    uint32_t offset, length, operation, end;
};

struct aether_link_ring_memory {
    _Alignas(64) _Atomic uint32_t posted;
    _Alignas(64) _Atomic uint32_t completed;
    struct aether_link_packet packets[AETHER_LINK_RING_PACKETS];
    int32_t results[AETHER_LINK_RING_PACKETS];
    _Alignas(64) uint8_t bytes[AETHER_LINK_RING_BYTES];
};

struct aether_link_ring {
    aether_handle_t memory;
    struct aether_link_ring_memory *local;
    const struct aether_link_ring_memory *peer;
    uint32_t posted, completed, reaped;
    uint32_t written, reclaimed;
};

int aether_link_ring_create(struct aether_link_ring *ring);
int aether_link_ring_offer(struct aether_link_ring *ring, aether_handle_t peer);
int aether_link_ring_map(struct aether_link_ring *ring,
                         const struct aether_completion *c,
                         aether_handle_t memory);
void aether_link_ring_close(struct aether_link_ring *ring);
uint8_t *aether_link_ring_reserve(struct aether_link_ring *ring,
                                  uint32_t length);
void aether_link_ring_push(struct aether_link_ring *ring, const uint8_t *bytes,
                           uint32_t length, uint32_t operation);
int aether_link_ring_available(const struct aether_link_ring *ring);
int aether_link_ring_peek(const struct aether_link_ring *ring, uint32_t index,
                          struct aether_link_packet *packet);
void aether_link_ring_complete(struct aether_link_ring *ring, int result);
int aether_link_ring_reap_count(const struct aether_link_ring *ring);
int aether_link_ring_reap(struct aether_link_ring *ring);
int aether_link_ring_kick(struct aether_link_ring *ring,
                          aether_handle_t channel);

#endif
