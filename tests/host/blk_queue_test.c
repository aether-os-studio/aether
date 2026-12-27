#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/block/virtio-blk/blk.c"

static unsigned int callbacks, resets, unmaps, destroyed, closed;
static int expected_result;
static uint32_t expected_length;
static uint8_t expected_byte;
static bool synchronization_fails, allocation_fails;
static unsigned int allocations;
static unsigned int status_reads, acknowledgements, synchronizations;
static int64_t clock_now = 1;
static uint32_t device_status = VIRTIO_STATUS_DRIVER_OK, interrupt_status;

int64_t aether_dma_create(aether_handle_t device, size_t size) {
    (void)device;
    assert(size == SLOT_SIZE);
    if (allocation_fails)
        return AETHER_NO_MEMORY;
    ++allocations;
    void *memory = calloc(1, size);
    return memory != NULL ? (int64_t)(uintptr_t)memory : AETHER_NO_MEMORY;
}
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info) {
    info->address = memory;
    return AETHER_OK;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, size_t size, uint32_t protection) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protection;
    return (int64_t)memory;
}
int aether_dma_sync(aether_handle_t memory, size_t offset, size_t size,
                    uint32_t direction) {
    ++synchronizations;
    (void)memory;
    (void)offset;
    (void)size;
    (void)direction;
    return synchronization_fails ? AETHER_FAULT : AETHER_OK;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    (void)space;
    assert(size == DMA_SIZE || size == SLOT_SIZE);
    ++unmaps;
    free((void *)(uintptr_t)address);
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle != 0);
    ++destroyed;
    return AETHER_OK;
}
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return clock_now;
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
    ++status_reads;
    return device_status;
}
static void notify(struct virtio_transport *transport, uint16_t queue) {
    (void)transport;
    assert(queue == 0);
}
static uint32_t acknowledge(struct virtio_transport *transport) {
    (void)transport;
    ++acknowledgements;
    uint32_t pending = interrupt_status;
    interrupt_status = 0;
    return pending;
}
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
    assert(virtio_blk_poll(&block) == AETHER_OK);
    assert(status_reads == 0 && acknowledgements == 0 && synchronizations == 0);
    uint8_t bytes[512];
    memset(bytes, 0x5a, sizeof(bytes));
    assert(virtio_blk_submit(&block, VIRTIO_BLK_WRITE, 1, bytes, sizeof(bytes),
                             &callbacks, completed) == AETHER_OK);
    memset(bytes, 0, sizeof(bytes));
    const uint8_t *written = (const void *)(block.buffers[0].mapping + 8192);
    for (size_t index = 0; index < sizeof(bytes); ++index)
        assert(written[index] == 0x5a);
    assert(virtio_blk_busy(&block));
    expected_result = AETHER_FAULT;
    expected_length = 0;
    virtio_blk_stop(&block);
    assert(callbacks == 1 && !virtio_blk_busy(&block));
    assert(unmaps == 2 && destroyed == 2 && closed == 1);
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_CLOSED);
    assert(callbacks == 1);

    block = make_block();
    expected_result = AETHER_OK;
    expected_length = 512;
    expected_byte = 0xa5;
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_OK);
    assert(virtio_blk_poll(&block) == AETHER_OK);
    assert(callbacks == 1 && acknowledgements == 1 && virtio_blk_busy(&block));
    assert(status_reads == 0);
    memset((void *)(block.buffers[0].mapping + 8192), expected_byte, 512);
    *(uint8_t *)(block.buffers[0].mapping + 4096) = 0;
    struct used_ring *used = (void *)(block.mapping + USED_OFFSET);
    used->entries[0] = (struct used_element){.id = 0, .length = 513};
    used->index = 1;
    assert(virtio_blk_poll(&block) == AETHER_OK);
    assert(callbacks == 2 && !virtio_blk_busy(&block));
    assert(acknowledgements == 1 && status_reads == 0);
    unsigned int previous_status = status_reads,
                 previous_sync = synchronizations;
    assert(virtio_blk_poll(&block) == AETHER_OK);
    assert(status_reads == previous_status &&
           synchronizations == previous_sync && acknowledgements == 1);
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
    assert(callbacks == 3 && unmaps == 4 && destroyed == 4 && closed == 2);
    assert(resets >= 2);
    block = make_block();
    unsigned int before = allocations;
    allocation_fails = true;
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_NO_MEMORY);
    assert(!virtio_blk_busy(&block) && block.available == 0);
    allocation_fails = false;
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot) {
        assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, slot, NULL, 512,
                                 &callbacks, completed) == AETHER_OK);
        assert(allocations == before + slot + 1);
        memset((void *)(block.buffers[slot].mapping + 8192), expected_byte,
               512);
        *(uint8_t *)(block.buffers[slot].mapping + 4096) = 0;
    }
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_BUSY);
    used = (void *)(block.mapping + USED_OFFSET);
    for (unsigned int at = 0; at < VIRTIO_BLK_SLOTS; ++at)
        used->entries[at] = (struct used_element){
            .id = (VIRTIO_BLK_SLOTS - at - 1) * 3, .length = 513};
    used->index = VIRTIO_BLK_SLOTS;
    expected_result = AETHER_OK;
    expected_length = 512;
    assert(virtio_blk_poll(&block) == AETHER_OK && !virtio_blk_busy(&block));
    assert(callbacks == 3 + VIRTIO_BLK_SLOTS);
    virtio_blk_stop(&block);

    block = make_block();
    for (unsigned int at = 0; at < 2; ++at) {
        assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512,
                                 &callbacks, completed) == AETHER_OK);
        memset((void *)(block.buffers[0].mapping + 8192), expected_byte, 512);
        *(uint8_t *)(block.buffers[0].mapping + 4096) = 0;
        used = (void *)(block.mapping + USED_OFFSET);
        used->entries[at] = (struct used_element){.id = 0, .length = 513};
        used->index = (uint16_t)(at + 1);
        clock_now += CONFIG_INTERVAL;
        interrupt_status = VIRTIO_INTERRUPT_CONFIG;
        previous_status = status_reads;
        if (at != 0) {
            device_status |= VIRTIO_STATUS_NEEDS_RESET;
            expected_result = AETHER_FAULT;
            expected_length = 0;
        }
        assert(virtio_blk_poll(&block) == (at == 0 ? AETHER_OK : AETHER_FAULT));
        assert(status_reads == previous_status + 1 && interrupt_status == 0);
        assert(!virtio_blk_busy(&block));
    }
    assert(callbacks == 5 + VIRTIO_BLK_SLOTS);
    virtio_blk_stop(&block);
    device_status = VIRTIO_STATUS_DRIVER_OK;
    block = make_block();
    unsigned int previous_ack = acknowledgements;
    expected_result = AETHER_OK;
    expected_length = 512;
    for (unsigned int at = 0; at < 256; ++at) {
        assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512,
                                 &callbacks, completed) == AETHER_OK);
        memset((void *)(block.buffers[0].mapping + 8192), expected_byte, 512);
        *(uint8_t *)(block.buffers[0].mapping + 4096) = 0;
        used = (void *)(block.mapping + USED_OFFSET);
        used->entries[at % VIRTIO_BLK_QUEUE_SIZE] =
            (struct used_element){.id = 0, .length = 513};
        used->index = (uint16_t)(at + 1);
        ++clock_now;
        assert(virtio_blk_poll(&block) == AETHER_OK &&
               !virtio_blk_busy(&block));
    }
    assert(acknowledgements == previous_ack + 1);
    assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, 0, NULL, 512, &callbacks,
                             completed) == AETHER_OK);
    device_status |= VIRTIO_STATUS_NEEDS_RESET;
    interrupt_status = VIRTIO_INTERRUPT_CONFIG;
    expected_result = AETHER_FAULT;
    expected_length = 0;
    clock_now += CONFIG_INTERVAL;
    assert(virtio_blk_poll(&block) == AETHER_FAULT && !virtio_blk_busy(&block));
    assert(acknowledgements == previous_ack + 2 && interrupt_status == 0);
    virtio_blk_stop(&block);

    device_status = VIRTIO_STATUS_DRIVER_OK;
    block = make_block();
    block.transport.dma_coherent = true;
    previous_sync = synchronizations;
    expected_result = AETHER_OK;
    expected_length = 512;
    /* Coherent DMA still publishes every slot and observes device completions.
       Unknown domains above must retain their synchronization failure path. */
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot) {
        assert(virtio_blk_submit(&block, VIRTIO_BLK_READ, slot, NULL, 512,
                                 &callbacks, completed) == AETHER_OK);
        memset((void *)(block.buffers[slot].mapping + 8192), expected_byte,
               512);
        *(uint8_t *)(block.buffers[slot].mapping + 4096) = 0;
    }
    unsigned int previous_callbacks = callbacks;
    for (unsigned int poll = 0; poll < 256; ++poll)
        assert(virtio_blk_poll(&block) == AETHER_OK);
    assert(callbacks == previous_callbacks);
    used = (void *)(block.mapping + USED_OFFSET);
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot)
        used->entries[slot] =
            (struct used_element){.id = slot * 3, .length = 513};
    used->index = VIRTIO_BLK_SLOTS;
    assert(virtio_blk_poll(&block) == AETHER_OK && !virtio_blk_busy(&block));
    assert(callbacks == previous_callbacks + VIRTIO_BLK_SLOTS);
    assert(synchronizations == previous_sync);
    virtio_blk_stop(&block);
    puts("virtio-blk: lazy buffers, full queue, OOM, completion and stop "
         "passed");
    return 0;
}
