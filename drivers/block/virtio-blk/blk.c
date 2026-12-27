#include <aether/ddi.h>
#include "blk.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

#define DMA_SIZE 12288U
#define AVAILABLE_OFFSET 4096U
#define USED_OFFSET 8192U
#define SLOT_SIZE (8192U + VIRTIO_BLK_TRANSFER)
#define FEATURE_RO (UINT64_C(1) << 5)
#define FEATURE_FLUSH (UINT64_C(1) << 9)
#define CONFIG_INTERVAL INT64_C(1000000)

static inline int block_dma_sync(const struct virtio_blk *block,
                                 aether_handle_t memory, size_t offset,
                                 size_t length, uint32_t direction) {
    return block->transport.dma_coherent
               ? AETHER_OK
               : aether_dma_sync(memory, offset, length, direction);
}

struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
};

struct available_ring {
    uint16_t flags;
    uint16_t index;
    uint16_t entries[VIRTIO_BLK_QUEUE_SIZE];
};

struct used_element {
    uint32_t id, length;
};
struct used_ring {
    uint16_t flags;
    uint16_t index;
    struct used_element entries[VIRTIO_BLK_QUEUE_SIZE];
};

struct block_header {
    uint32_t type, reserved;
    uint64_t sector;
};

static int prepare_slot(struct virtio_blk *block, unsigned int slot) {
    if (block->buffers[slot].dma != 0)
        return AETHER_OK;
    int64_t memory = ddi_dma_create(block->transport.device, SLOT_SIZE);
    if (memory < 0)
        return (int)memory;
    struct aether_dma_info info;
    int result = aether_dma_info((aether_handle_t)memory, &info);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return result;
    }
    int64_t mapping = aether_map_any(0, (aether_handle_t)memory, 0, SLOT_SIZE,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return (int)mapping;
    }
    block->buffers[slot].dma = (aether_handle_t)memory;
    block->buffers[slot].mapping = (uintptr_t)mapping;
    block->buffers[slot].physical = info.address;
    return AETHER_OK;
}

int virtio_blk_start(struct virtio_blk *block) {
    struct virtio_transport *transport = &block->transport;
    if (transport->device_id != VIRTIO_BLK_DEVICE_ID)
        return AETHER_NOT_SUPPORTED;
    int result = virtio_reset(transport);
    if (result != AETHER_OK)
        return result;
    transport->ops->set_status(transport, VIRTIO_STATUS_ACKNOWLEDGE);
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    transport->ops->set_status(transport, status);
    uint64_t features = transport->ops->features(transport);
    if ((features & VIRTIO_F_VERSION_1) == 0)
        return AETHER_NOT_SUPPORTED;
    features &= VIRTIO_F_VERSION_1 | FEATURE_RO | FEATURE_FLUSH;
    block->readonly = (features & FEATURE_RO) != 0;
    block->flush = (features & FEATURE_FLUSH) != 0;
    transport->ops->set_features(transport, features);
    status |= VIRTIO_STATUS_FEATURES_OK;
    transport->ops->set_status(transport, status);
    if ((transport->ops->status(transport) & VIRTIO_STATUS_FEATURES_OK) == 0)
        return AETHER_NOT_SUPPORTED;
    bool stable = false;
    for (unsigned int attempt = 0; attempt < 16; ++attempt) {
        uint32_t generation = transport->ops->generation(transport);
        uint64_t low = transport->ops->config(transport, 0);
        block->sectors =
            low | ((uint64_t)transport->ops->config(transport, 4) << 32);
        if (generation == transport->ops->generation(transport)) {
            stable = true;
            break;
        }
    }
    if (!stable || block->sectors == 0)
        return AETHER_INVALID;
    int64_t memory = ddi_dma_create(transport->device, DMA_SIZE);
    if (memory < 0)
        return (int)memory;
    block->dma = (uint64_t)memory;
    struct aether_dma_info info;
    result = aether_dma_info(block->dma, &info);
    if (result != AETHER_OK)
        return result;
    int64_t dma_address = aether_map_any(0, block->dma, 0, DMA_SIZE,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (dma_address < 0)
        return (int)dma_address;
    block->mapping = (uintptr_t)dma_address;
    block->physical = info.address;
    memset((void *)(uintptr_t)dma_address, 0, DMA_SIZE);
    struct available_ring *available =
        (void *)((uintptr_t)dma_address + AVAILABLE_OFFSET);
    available->flags = 1;
    result = block_dma_sync(block, block->dma, 0, DMA_SIZE,
                            AETHER_DMA_BIDIRECTIONAL);
    if (result != AETHER_OK)
        return result;
    atomic_thread_fence(memory_order_release);
    result = transport->ops->queue(
        transport, 0, VIRTIO_BLK_QUEUE_SIZE, info.address,
        info.address + AVAILABLE_OFFSET, info.address + USED_OFFSET);
    if (result != AETHER_OK)
        return result;
    transport->ops->set_status(transport, status | VIRTIO_STATUS_DRIVER_OK);
    return AETHER_OK;
}

int virtio_blk_submit(struct virtio_blk *block, uint32_t operation,
                      uint64_t sector, const void *data, uint32_t length,
                      void *context, virtio_blk_complete complete) {
    if (complete == NULL)
        return AETHER_INVALID;
    if (block->failed)
        return AETHER_CLOSED;
    if (operation != VIRTIO_BLK_READ && operation != VIRTIO_BLK_WRITE &&
        operation != VIRTIO_BLK_FLUSH)
        return AETHER_NOT_SUPPORTED;
    if (operation == VIRTIO_BLK_FLUSH) {
        if (!block->flush)
            return AETHER_NOT_SUPPORTED;
        if (length != 0 || sector != 0)
            return AETHER_INVALID;
    } else if (length == 0 || length > VIRTIO_BLK_TRANSFER ||
               length % 512 != 0 || sector >= block->sectors ||
               length / 512 > block->sectors - sector) {
        return AETHER_INVALID;
    }
    if (operation == VIRTIO_BLK_WRITE && (block->readonly || data == NULL))
        return block->readonly ? AETHER_DENIED : AETHER_INVALID;
    unsigned int slot = 0;
    while (slot < VIRTIO_BLK_SLOTS && block->requests[slot].active)
        ++slot;
    if (slot == VIRTIO_BLK_SLOTS)
        return AETHER_BUSY;
    int result = prepare_slot(block, slot);
    if (result != AETHER_OK)
        return result;
    uintptr_t buffer_mapping = block->buffers[slot].mapping;
    uint64_t buffer_physical = block->buffers[slot].physical;
    aether_handle_t buffer_dma = block->buffers[slot].dma;
    struct block_header *header = (void *)buffer_mapping;
    *header = (struct block_header){.type = operation, .sector = sector};
    uint8_t *status = (void *)(buffer_mapping + 4096);
    *status = UINT8_MAX;
    void *buffer = (void *)(buffer_mapping + 8192);
    if (operation == VIRTIO_BLK_WRITE)
        memcpy(buffer, data, length);
    struct descriptor *descriptors = (void *)block->mapping;
    uint16_t head = (uint16_t)(slot * 3);
    descriptors[head] = (struct descriptor){buffer_physical, sizeof(*header), 1,
                                            (uint16_t)(head + 1)};
    if (length != 0) {
        descriptors[head + 1] = (struct descriptor){
            buffer_physical + 8192, length,
            (uint16_t)(1U | (operation == VIRTIO_BLK_READ ? 2U : 0U)),
            (uint16_t)(head + 2)};
    }
    descriptors[head + (length == 0 ? 1 : 2)] =
        (struct descriptor){buffer_physical + 4096, 1, 2, 0};
    result = block_dma_sync(block, buffer_dma, 0, 8192 + length,
                            AETHER_DMA_BIDIRECTIONAL);
    if (result == AETHER_OK)
        result = block_dma_sync(block, block->dma, 0, AVAILABLE_OFFSET,
                                AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK)
        return result;
    block->requests[slot] = (struct virtio_blk_request){
        .active = true,
        .operation = operation,
        .length = length,
        .context = context,
        .complete = complete,
        .deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(5000000000)};
    struct available_ring *available =
        (void *)(block->mapping + AVAILABLE_OFFSET);
    available->entries[block->available % VIRTIO_BLK_QUEUE_SIZE] = head;
    result = block_dma_sync(block, block->dma, AVAILABLE_OFFSET,
                            sizeof(*available), AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        block->failed = true;
        return AETHER_OK;
    }
    atomic_thread_fence(memory_order_release);
    available->index = ++block->available;
    result = block_dma_sync(block, block->dma, AVAILABLE_OFFSET,
                            sizeof(*available), AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        block->failed = true;
        return AETHER_OK;
    }
    atomic_thread_fence(memory_order_seq_cst);
    block->transport.ops->notify(&block->transport, 0);
    return AETHER_OK;
}

static int fail_requests(struct virtio_blk *block) {
    block->failed = true;
    (void)virtio_reset(&block->transport);
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot) {
        if (!block->requests[slot].active)
            continue;
        void *context = block->requests[slot].context;
        block->requests[slot].active = false;
        block->requests[slot].complete(context, AETHER_FAULT, NULL, 0);
    }
    return AETHER_FAULT;
}

bool virtio_blk_busy(const struct virtio_blk *block) {
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot)
        if (block->requests[slot].active)
            return true;
    return false;
}

int virtio_blk_poll(struct virtio_blk *block) {
    if (block->failed)
        return fail_requests(block);
    /* Cached filesystem work has no device completion to poll. */
    if (!virtio_blk_busy(block))
        return AETHER_OK;
    int result = block_dma_sync(block, block->dma, USED_OFFSET, 4096,
                                AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return fail_requests(block);
    volatile struct used_ring *used = (void *)(block->mapping + USED_OFFSET);
    uint16_t end = used->index;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    atomic_thread_fence(memory_order_acquire);
    if ((uint16_t)(end - block->used) > VIRTIO_BLK_SLOTS)
        return fail_requests(block);
    if (now >= block->config_after) {
        block->config_after = now + CONFIG_INTERVAL;
        uint32_t pending = block->transport.ops->acknowledge(&block->transport);
        /* Configuration checks are bounded; completions need only DMA reads.
         * Also detect NEEDS_RESET when a broken device stops completing. */
        if ((pending & VIRTIO_INTERRUPT_CONFIG) != 0 &&
            (block->transport.ops->status(&block->transport) &
             (VIRTIO_STATUS_NEEDS_RESET | VIRTIO_STATUS_FAILED)) != 0)
            return fail_requests(block);
    }
    while (block->used != end) {
        struct used_element element =
            used->entries[block->used % VIRTIO_BLK_QUEUE_SIZE];
        if (element.id % 3 != 0 || element.id / 3 >= VIRTIO_BLK_SLOTS)
            return fail_requests(block);
        unsigned int slot = element.id / 3;
        struct virtio_blk_request request = block->requests[slot];
        if (!request.active)
            return fail_requests(block);
        uintptr_t buffer_mapping = block->buffers[slot].mapping;
        result = block_dma_sync(block, block->buffers[slot].dma, 4096,
                                4096 + request.length, AETHER_DMA_FROM_DEVICE);
        if (result != AETHER_OK)
            return fail_requests(block);
        uint8_t status = *(volatile uint8_t *)(buffer_mapping + 4096);
        uint32_t expected =
            request.operation == VIRTIO_BLK_READ ? request.length + 1 : 1;
        if (element.length == 0 || element.length > expected || status > 2 ||
            (status == 0 && element.length != expected))
            return fail_requests(block);
        block->requests[slot].active = false;
        ++block->used;
        result = status == 0   ? AETHER_OK
                 : status == 2 ? AETHER_NOT_SUPPORTED
                               : AETHER_FAULT;
        request.complete(request.context, result,
                         (void *)(buffer_mapping + 8192),
                         result == AETHER_OK ? request.length : 0);
    }
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot) {
        if (block->requests[slot].active &&
            now >= block->requests[slot].deadline)
            return fail_requests(block);
    }
    return AETHER_OK;
}

void virtio_blk_stop(struct virtio_blk *block) {
    (void)fail_requests(block);
    for (unsigned int slot = 0; slot < VIRTIO_BLK_SLOTS; ++slot) {
        if (block->buffers[slot].mapping != 0)
            (void)aether_unmap(0, block->buffers[slot].mapping, SLOT_SIZE);
        if (block->buffers[slot].dma != 0)
            (void)aether_destroy_handle(block->buffers[slot].dma);
        block->buffers[slot].mapping = 0;
        block->buffers[slot].dma = 0;
    }
    if (block->mapping != 0)
        (void)aether_unmap(0, block->mapping, DMA_SIZE);
    if (block->dma != 0)
        (void)aether_destroy_handle(block->dma);
    virtio_transport_close(&block->transport);
    block->failed = true;
}
