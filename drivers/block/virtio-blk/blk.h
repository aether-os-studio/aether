#ifndef VIRTIO_BLK_H
#define VIRTIO_BLK_H

#include <virtio/transport.h>

/* The virtio device id a block device is. */
#define VIRTIO_BLK_DEVICE_ID 2U
#define VIRTIO_BLK_SLOTS 16U
#define VIRTIO_BLK_TRANSFER 65536U
#define VIRTIO_BLK_QUEUE_SIZE 64U
#define VIRTIO_BLK_READ 0U
#define VIRTIO_BLK_WRITE 1U
#define VIRTIO_BLK_FLUSH 4U

typedef void (*virtio_blk_complete)(void *context, int result, void *data,
                                    uint32_t length);

struct virtio_blk_request {
    bool active;
    uint32_t operation;
    uint32_t length;
    int64_t deadline;
    void *context;
    virtio_blk_complete complete;
};

struct virtio_blk {
    struct virtio_transport transport;
    aether_handle_t dma;
    uintptr_t mapping;
    uint64_t physical;
    uint64_t sectors;
    int64_t config_after;
    uint16_t available;
    uint16_t used;
    bool readonly;
    bool flush;
    bool failed;
    struct virtio_blk_request requests[VIRTIO_BLK_SLOTS];
    /* Allocate a transfer buffer when its slot is first used; keep all slots
     * available, so parallel I/O can grow to the full queue depth. */
    struct {
        aether_handle_t dma;
        uintptr_t mapping;
        uint64_t physical;
    } buffers[VIRTIO_BLK_SLOTS];
};

/* Maps the DMA pool wherever the kernel finds room and records the address in
 * `block->mapping`; the device sees `block->physical`, not this address. */
int virtio_blk_start(struct virtio_blk *block);
int virtio_blk_submit(struct virtio_blk *block, uint32_t operation,
                      uint64_t sector, const void *data, uint32_t length,
                      void *context, virtio_blk_complete complete);
int virtio_blk_poll(struct virtio_blk *block);
/* Whether the device owes this driver an answer: a request in a slot that has
 * not been given back. */
bool virtio_blk_busy(const struct virtio_blk *block);
void virtio_blk_stop(struct virtio_blk *block);

#endif
