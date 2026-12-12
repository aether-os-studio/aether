#include <aether/net-link-ring.h>
#include <aether/syscall.h>

#define PACKET_MASK (AETHER_LINK_RING_PACKETS - 1U)
#define BYTE_MASK (AETHER_LINK_RING_BYTES - 1U)
#define RING_SIZE                                                              \
    ((sizeof(struct aether_link_ring_memory) + AETHER_PAGE_SIZE - 1) &         \
     ~(AETHER_PAGE_SIZE - 1))

int aether_link_ring_create(struct aether_link_ring *ring) {
    int64_t memory =
        aether_memory_create(RING_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t address = aether_map_any(0, (aether_handle_t)memory, 0, RING_SIZE,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return (int)address;
    }
    ring->memory = (aether_handle_t)memory;
    ring->local = (void *)(uintptr_t)address;
    atomic_init(&ring->local->posted, 0);
    atomic_init(&ring->local->completed, 0);
    return AETHER_OK;
}

int aether_link_ring_offer(struct aether_link_ring *ring,
                           aether_handle_t peer) {
    int r = aether_link_send(
        peer, (struct aether_link_message){.operation = AETHER_LINK_BUFFER}, 0,
        ring->memory, AETHER_RIGHT_MAP | AETHER_RIGHT_READ, RING_SIZE);
    if (!r) {
        (void)aether_destroy_handle(ring->memory);
        ring->memory = 0;
    }
    return r;
}

int aether_link_ring_map(struct aether_link_ring *ring,
                         const struct aether_completion *c,
                         aether_handle_t memory) {
    if (ring->peer || !memory || c->flags != AETHER_COMPLETION_MEMORY ||
        c->offset || c->cookie || c->length != RING_SIZE)
        return AETHER_INVALID;
    int64_t address = aether_map_any(0, memory, 0, RING_SIZE, AETHER_PROT_READ);
    if (address < 0)
        return (int)address;
    ring->peer = (const void *)(uintptr_t)address;
    return AETHER_OK;
}

void aether_link_ring_close(struct aether_link_ring *ring) {
    if (ring->peer)
        (void)aether_unmap(0, (uintptr_t)ring->peer, RING_SIZE);
    if (ring->local)
        (void)aether_unmap(0, (uintptr_t)ring->local, RING_SIZE);
    if (ring->memory)
        (void)aether_destroy_handle(ring->memory);
}

uint8_t *aether_link_ring_reserve(struct aether_link_ring *ring,
                                  uint32_t length) {
    if (ring->posted - ring->reaped == AETHER_LINK_RING_PACKETS)
        return NULL;
    uint32_t offset = ring->written & BYTE_MASK;
    uint32_t tail = AETHER_LINK_RING_BYTES - offset;
    uint32_t padding = length > tail ? tail : 0;
    if (length + padding >
        AETHER_LINK_RING_BYTES - (ring->written - ring->reclaimed))
        return NULL;
    return ring->local->bytes + (padding ? 0 : offset);
}

void aether_link_ring_push(struct aether_link_ring *ring, const uint8_t *bytes,
                           uint32_t length, uint32_t operation) {
    uint32_t offset = (uint32_t)(bytes - ring->local->bytes);
    ring->written += ((offset - ring->written) & BYTE_MASK) + length;
    ring->local->packets[ring->posted++ & PACKET_MASK] =
        (struct aether_link_packet){offset, length, operation, ring->written};
}

int aether_link_ring_available(const struct aether_link_ring *ring) {
    uint32_t posted =
        atomic_load_explicit(&ring->peer->posted, memory_order_acquire);
    uint32_t count = posted - ring->completed;
    return count <= AETHER_LINK_RING_PACKETS ? (int)count : AETHER_INVALID;
}

int aether_link_ring_peek(const struct aether_link_ring *ring, uint32_t index,
                          struct aether_link_packet *packet) {
    *packet = ring->peer->packets[(ring->completed + index) & PACKET_MASK];
    return packet->offset < AETHER_LINK_RING_BYTES && packet->length &&
                   packet->length <= AETHER_LINK_RING_BYTES - packet->offset
               ? AETHER_OK
               : AETHER_INVALID;
}

void aether_link_ring_complete(struct aether_link_ring *ring, int result) {
    ring->local->results[ring->completed++ & PACKET_MASK] = result;
}

int aether_link_ring_reap_count(const struct aether_link_ring *ring) {
    uint32_t completed =
        atomic_load_explicit(&ring->peer->completed, memory_order_acquire);
    uint32_t published =
        atomic_load_explicit(&ring->local->posted, memory_order_relaxed);
    uint32_t count = completed - ring->reaped;
    return count <= published - ring->reaped ? (int)count : AETHER_INVALID;
}

int aether_link_ring_reap(struct aether_link_ring *ring) {
    uint32_t slot = ring->reaped++ & PACKET_MASK;
    ring->reclaimed = ring->local->packets[slot].end;
    return ring->peer->results[slot];
}

int aether_link_ring_kick(struct aether_link_ring *ring,
                          aether_handle_t channel) {
    if (ring->posted ==
            atomic_load_explicit(&ring->local->posted, memory_order_relaxed) &&
        ring->completed ==
            atomic_load_explicit(&ring->local->completed, memory_order_relaxed))
        return AETHER_OK;
    atomic_store_explicit(&ring->local->posted, ring->posted,
                          memory_order_release);
    atomic_store_explicit(&ring->local->completed, ring->completed,
                          memory_order_release);
    int r = aether_link_send(
        channel, (struct aether_link_message){.operation = AETHER_LINK_KICK}, 0,
        0, 0, 0);
    /* A full queue already wakes the peer, which drains it before checking
     * the cursors. Packet lifetime is governed by the cursors alone. */
    return r == AETHER_BUSY ? AETHER_OK : r;
}
