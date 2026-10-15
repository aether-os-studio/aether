#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/virtio-blk/blk.c"

static unsigned int callbacks, resets, unmaps, destroyed, closed;
static int expected_result;
static uint32_t expected_length;
static uint8_t expected_byte;
static bool synchronization_fails;

int64_t aether_dma_create(aether_handle_t device, size_t size) {
    (void)device;
    (void)size;
    return AETHER_NOT_SUPPORTED;
}
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info) {
    (void)memory;
    (void)info;
    return AETHER_NOT_SUPPORTED;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, size_t size, uint32_t protection) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protection;
    return AETHER_NOT_SUPPORTED;
}
int aether_dma_sync(aether_handle_t memory, size_t offset, size_t size,
                    uint32_t direction) {
    (void)memory;
    (void)offset;
    (void)size;
    (void)direction;
    return synchronization_fails ? AETHER_FAULT : AETHER_OK;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    (void)space;
    assert(size == DMA_SIZE);
    ++unmaps;
    free((void *)(uintptr_t)address);
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle == 1);
    ++destroyed;
    return AETHER_OK;
}
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return 1;
}
int virtio_reset(struct virtio_transport *transport) {
    (void)transport;
    ++resets;
    return AETHER_OK;
}
void virtio_transport_close(struct virtio_transport *transport) {
    (void)transport;
    ++closed;
}
static uint32_t status(struct virtio_transport *transport) {
    (void)transport;
    return VIRTIO_STATUS_DRIVER_OK;
}
static void notify(struct virtio_transport *transport, uint16_t queue) {
    (void)transport;
    assert(queue == 0);
}
static void acknowledge(struct virtio_transport *transport) { (void)transport; }
static const struct virtio_transport_ops transport_ops = {
    .status = status, .notify = notify, .acknowledge = acknowledge};
static struct virtio_blk make_block(void) {
    void *mapping = calloc(1, DMA_SIZE);
    assert(mapping != NULL);
    return (struct virtio_blk){.transport = {.ops = &transport_ops},
                               .mapping = (uintptr_t)mapping,
                               .dma = 1,
                               .physical = (uintptr_t)mapping,
                               .sectors = 1024,
                               .flush = true};
}
static void completed(void *context, int result, void *data, uint32_t length) {
    assert(context == &callbacks);
    assert(result == expected_result);
    assert(length == expected_length);
    if (result == AETHER_OK && length != 0) {
        const uint8_t *bytes = data;
        for (uint32_t index = 0; index < length; ++index)
            assert(bytes[index] == expected_byte);
    }
    ++callbacks;
}
int main(void) {
    struct virtio_blk block = make_block();
    uint8_t bytes[512];
    memset(bytes, 0x5a, sizeof(bytes));
    assert(virtio_blk_submit(&block, VIRTIO_BLK_WRITE, 1, bytes, sizeof(bytes),
                             &callbacks, completed) == AETHER_OK);
    memset(bytes, 0, sizeof(bytes));
    const uint8_t *written =
        (const void *)(block.mapping + slot_offset(0) + 8192);
    for (size_t index = 0; index < sizeof(bytes); ++index)
        assert(written[index] == 0x5a);
    assert(virtio_blk_busy(&block));
    expected_result = AETHER_FAULT;
    expected_length = 0;
    virtio_blk_stop(&block);
    assert(callbacks == 1 && !virtio_blk_busy(&block));
    assert(unmaps == 1 && destroyed == 1 && closed == 1);
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_CLOSED);
    assert(callbacks == 1);

    block = make_block();
    expected_result = AETHER_OK;
    expected_length = 512;
    expected_byte = 0xa5;
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_OK);
    memset((void *)(block.mapping + slot_offset(0) + 8192), expected_byte, 512);
    *(uint8_t *)(block.mapping + slot_offset(0) + 4096) = 0;
    struct used_ring *used = (void *)(block.mapping + USED_OFFSET);
    used->entries[0] = (struct used_element){.id = 0, .length = 513};
    used->index = 1;
    assert(virtio_blk_poll(&block) == AETHER_OK);
    assert(callbacks == 2 && !virtio_blk_busy(&block));
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 1024, NULL, 512,
                             &callbacks, completed) == AETHER_INVALID);
    assert(callbacks == 2);

    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_OK);
    expected_result = AETHER_FAULT;
    expected_length = 0;
    synchronization_fails = true;
    assert(virtio_blk_poll(&block) == AETHER_FAULT);
    assert(callbacks == 3 && !virtio_blk_busy(&block));
    synchronization_fails = false;
    virtio_blk_stop(&block);
    assert(callbacks == 3 && unmaps == 2 && destroyed == 2 && closed == 2);
    assert(resets >= 2);
    puts("virtio-blk: completion data, rejection, failure and stop passed");
    return 0;
}
