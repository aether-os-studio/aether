#include <aether/ddi.h>
#include "gpu.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

/* The pool the device and the driver share. */
#define DESCRIPTOR_OFFSET 0U
#define AVAILABLE_OFFSET 4096U
#define USED_OFFSET 8192U
#define SLOT_OFFSET 12288U

/* Every ring entry is a 16-byte descriptor, and there are two per slot: the
 * command the device reads and the response it writes. */
#define DESCRIPTOR_SIZE 16U

/* A device that has stopped answering is not distinguishable from one that is
 * slow, so a command that has been outstanding for this long fails the device
 * rather than the request: the queue is drained in order, so one lost answer
 * means every answer behind it is lost too. */
#define COMMAND_TIMEOUT_NS INT64_C(5000000000)
#define CONFIG_CHECK_NS INT64_C(10000000)

struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
};

#define DESCRIPTOR_NEXT 1U
#define DESCRIPTOR_WRITE 2U
#define DESCRIPTOR_INDIRECT 4U
#define INDIRECT_ENTRIES 128U
#define VIRTIO_F_INDIRECT (UINT64_C(1) << 28)

struct available_ring {
    uint16_t flags;
    uint16_t index;
    uint16_t entries[VIRTIO_GPU_QUEUE_SIZE];
};

struct used_element {
    uint32_t id;
    uint32_t length;
};

struct used_ring {
    uint16_t flags;
    uint16_t index;
    struct used_element entries[VIRTIO_GPU_QUEUE_SIZE];
};

/* The device configuration, which is eight bytes of counters when VIRGL is not
 * negotiated and sixteen when it is. */
#define CONFIG_SCANOUTS 8U
#define CONFIG_CAPSETS 12U

static size_t pool_size(const struct virtio_gpu *gpu) {
    return SLOT_OFFSET + VIRTIO_GPU_SLOTS * ((size_t)gpu->command_capacity +
                                             VIRTIO_GPU_RESPONSE_CAPACITY);
}

static uint64_t slot_offset(const struct virtio_gpu *gpu, unsigned int slot) {
    return SLOT_OFFSET + slot * ((uint64_t)gpu->command_capacity +
                                 VIRTIO_GPU_RESPONSE_CAPACITY);
}

static size_t indirect_offset(const struct virtio_gpu *gpu) {
    return gpu->command_capacity - INDIRECT_ENTRIES * DESCRIPTOR_SIZE;
}

_Static_assert(sizeof(struct virtio_gpu_resource_attach_backing) +
                       VIRTIO_GPU_BACKING_ENTRIES *
                           sizeof(struct virtio_gpu_memory_entry) <=
                   VIRTIO_GPU_2D_COMMAND_CAPACITY,
               "2D command pool must fit every backing entry");

uint64_t virtio_gpu_address(const struct virtio_gpu *gpu, uint64_t offset) {
    return gpu->physical + offset;
}

/* Gives back everything the pool was made of. */
static void discard_pool(struct virtio_gpu *gpu) {
    if (gpu->mapping != 0) {
        (void)aether_unmap(0, gpu->mapping, pool_size(gpu));
        gpu->mapping = 0;
    }
    if (gpu->dma != 0) {
        (void)aether_destroy_handle(gpu->dma);
        gpu->dma = 0;
    }
}

int virtio_gpu_start(struct virtio_gpu *gpu) {
    struct virtio_transport *transport = &gpu->transport;
    if (transport->device_id != VIRTIO_GPU_DEVICE_ID)
        return AETHER_NOT_SUPPORTED;
    int result = virtio_reset(transport);
    if (result != AETHER_OK)
        return result;
    transport->ops->set_status(transport, VIRTIO_STATUS_ACKNOWLEDGE);
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER;
    transport->ops->set_status(transport, status);
    uint64_t features = transport->ops->features(transport);
    /* VERSION_1 is what makes the queue layout the one this driver implements,
     * and VIRGL is what makes the device a renderer. */
    if ((features & VIRTIO_F_VERSION_1) == 0)
        return AETHER_NOT_SUPPORTED;
    uint64_t negotiated = VIRTIO_F_VERSION_1;
    gpu->indirect = (features & VIRTIO_F_INDIRECT) != 0;
    if (gpu->indirect)
        negotiated |= VIRTIO_F_INDIRECT;
    bool virgl = (features & (UINT64_C(1) << VIRTIO_GPU_F_VIRGL)) != 0;
    if (virgl)
        negotiated |= UINT64_C(1) << VIRTIO_GPU_F_VIRGL;
    if (virgl) {
        uint64_t blob = UINT64_C(1) << VIRTIO_GPU_F_RESOURCE_BLOB;
        uint64_t context = UINT64_C(1) << VIRTIO_GPU_F_CONTEXT_INIT;
        negotiated |= features & (blob | context);
        gpu->blobs = (negotiated & blob) != 0;
        gpu->context_init = (negotiated & context) != 0;
    }
    transport->ops->set_features(transport, negotiated);
    status |= VIRTIO_STATUS_FEATURES_OK;
    transport->ops->set_status(transport, status);
    if ((transport->ops->status(transport) & VIRTIO_STATUS_FEATURES_OK) == 0)
        return AETHER_NOT_SUPPORTED;
    gpu->virgl = virgl;
    /* The large virgl stream buffers serve 3D devices. A 2D GPU needs only
     * enough room for the largest backing list, with the same queue depth. */
    gpu->command_capacity =
        virgl ? VIRTIO_GPU_COMMAND_CAPACITY : VIRTIO_GPU_2D_COMMAND_CAPACITY;
    gpu->scanouts = transport->ops->config(transport, CONFIG_SCANOUTS);
    gpu->capsets =
        virgl ? transport->ops->config(transport, CONFIG_CAPSETS) : 0U;
    if (gpu->scanouts == 0 || gpu->scanouts > VIRTIO_GPU_SCANOUT_LIMIT)
        return AETHER_INVALID;
    int64_t memory = ddi_dma_create(transport->device, pool_size(gpu));
    if (memory < 0)
        return (int)memory;
    gpu->dma = (uint64_t)memory;
    struct aether_dma_info info;
    result = aether_dma_info(gpu->dma, &info);
    if (result != AETHER_OK)
        return discard_pool(gpu), result;
    int64_t address = aether_map_any(0, gpu->dma, 0, pool_size(gpu),
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return discard_pool(gpu), (int)address;
    gpu->mapping = (uintptr_t)address;
    gpu->physical = info.address;
    memset((void *)gpu->mapping, 0, pool_size(gpu));
    struct available_ring *available =
        (void *)(gpu->mapping + AVAILABLE_OFFSET);
    /* The device must never interrupt, because this driver has no way to be
     * interrupted: it polls. */
    available->flags = 1;
    result =
        aether_dma_sync(gpu->dma, 0, pool_size(gpu), AETHER_DMA_BIDIRECTIONAL);
    if (result != AETHER_OK)
        return discard_pool(gpu), result;
    result = transport->ops->queue(
        transport, 0, VIRTIO_GPU_QUEUE_SIZE, info.address + DESCRIPTOR_OFFSET,
        info.address + AVAILABLE_OFFSET, info.address + USED_OFFSET);
    if (result != AETHER_OK)
        return discard_pool(gpu), result;
    transport->ops->set_status(transport, status | VIRTIO_STATUS_DRIVER_OK);
    return AETHER_OK;
}

static void fail_requests(struct virtio_gpu *gpu) {
    gpu->failed = true;
    (void)virtio_reset(&gpu->transport);
    for (unsigned int slot = 0; slot < VIRTIO_GPU_SLOTS; ++slot) {
        if (!gpu->requests[slot].active)
            continue;
        void *context = gpu->requests[slot].context;
        if (gpu->requests[slot].memory != 0)
            (void)aether_destroy_handle(gpu->requests[slot].memory);
        gpu->requests[slot].active = false;
        gpu->requests[slot].complete(context, AETHER_FAULT, NULL, 0);
    }
}

static int submit(struct virtio_gpu *gpu,
                  void (*complete)(void *context, int result,
                                   const void *response, uint32_t length),
                  void *context, const void *command, uint32_t length,
                  uint32_t type, aether_handle_t memory,
                  uint64_t payload_offset, uint32_t payload) {
    if (complete == NULL)
        return AETHER_INVALID;
    if (gpu->failed)
        return AETHER_CLOSED;
    if (length < sizeof(struct virtio_gpu_ctrl_hdr) ||
        length > gpu->command_capacity)
        return AETHER_INVALID;
    unsigned int slot = 0;
    while (slot < VIRTIO_GPU_SLOTS && gpu->requests[slot].active)
        ++slot;
    if (slot == VIRTIO_GPU_SLOTS)
        return AETHER_BUSY;
    size_t offset = slot_offset(gpu, slot);
    memcpy((void *)(gpu->mapping + offset), command, length);
    struct descriptor *descriptors = (void *)(gpu->mapping + DESCRIPTOR_OFFSET);
    uint16_t head = (uint16_t)(slot * 2U);
    descriptors[head] = (struct descriptor){.address = gpu->physical + offset,
                                            .length = length,
                                            .flags = DESCRIPTOR_NEXT,
                                            .next = (uint16_t)(head + 1U)};
    descriptors[head + 1] = (struct descriptor){
        .address = gpu->physical + offset + gpu->command_capacity,
        .length = VIRTIO_GPU_RESPONSE_CAPACITY,
        .flags = DESCRIPTOR_WRITE,
        .next = 0};
    aether_handle_t pinned = 0;
    int result;
    if (memory != 0) {
        if (payload == 0 || length > indirect_offset(gpu))
            return AETHER_INVALID;
        struct aether_dma_info info;
        result = aether_dma_info(memory, &info);
        if (result != AETHER_OK)
            return result;
        if (payload_offset > info.size || payload > info.size - payload_offset)
            return AETHER_INVALID;
        result = aether_dma_sync(memory, (size_t)payload_offset, payload,
                                 AETHER_DMA_TO_DEVICE);
        if (result != AETHER_OK)
            return result;
        if (gpu->indirect) {
            struct descriptor *chain =
                (void *)(gpu->mapping + offset + indirect_offset(gpu));
            chain[0] = descriptors[head];
            chain[0].next = 1;
            uint32_t entries = 1;
            uint64_t skip = payload_offset;
            uint32_t left = payload;
            for (uint32_t index = 0; left != 0; ++index) {
                struct aether_dma_run run;
                result = aether_dma_run(memory, index, &run);
                if (result != AETHER_OK)
                    return result;
                if (skip >= run.length) {
                    skip -= run.length;
                    continue;
                }
                if (entries >= INDIRECT_ENTRIES - 1U)
                    return AETHER_LIMIT;
                uint32_t take = run.length - skip < left
                                    ? (uint32_t)(run.length - skip)
                                    : left;
                chain[entries] =
                    (struct descriptor){.address = run.address + skip,
                                        .length = take,
                                        .flags = DESCRIPTOR_NEXT,
                                        .next = (uint16_t)(entries + 1U)};
                ++entries;
                left -= take;
                skip = 0;
            }
            chain[entries++] = descriptors[head + 1U];
            descriptors[head] = (struct descriptor){
                .address = gpu->physical + offset + indirect_offset(gpu),
                .length = entries * DESCRIPTOR_SIZE,
                .flags = DESCRIPTOR_INDIRECT};
            result = aether_dma_sync(gpu->dma, offset + indirect_offset(gpu),
                                     entries * DESCRIPTOR_SIZE,
                                     AETHER_DMA_TO_DEVICE);
            if (result != AETHER_OK)
                return result;
        } else {
            if (payload > gpu->command_capacity - length)
                return AETHER_LIMIT;
            int64_t mapping =
                aether_map_any(0, memory, 0, info.size, AETHER_PROT_READ);
            if (mapping < 0)
                return (int)mapping;
            memcpy((void *)(gpu->mapping + offset + length),
                   (const uint8_t *)(uintptr_t)mapping + payload_offset,
                   payload);
            (void)aether_unmap(0, (uint64_t)mapping, info.size);
            length += payload;
            descriptors[head].length = length;
        }
        int64_t handle = aether_duplicate_handle(memory, 0, AETHER_RIGHT_READ);
        if (handle < 0)
            return (int)handle;
        pinned = (aether_handle_t)handle;
    }
    result = aether_dma_sync(gpu->dma, offset, length, AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        if (pinned != 0)
            (void)aether_destroy_handle(pinned);
        return result;
    }
    result = aether_dma_sync(gpu->dma, DESCRIPTOR_OFFSET, AVAILABLE_OFFSET,
                             AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        if (pinned != 0)
            (void)aether_destroy_handle(pinned);
        return result;
    }
    gpu->requests[slot] = (struct virtio_gpu_request){
        .active = true,
        .memory = pinned,
        .type = type,
        .length = length,
        .context = context,
        .complete = complete,
        .deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + COMMAND_TIMEOUT_NS};
    struct available_ring *available =
        (void *)(gpu->mapping + AVAILABLE_OFFSET);
    available->entries[gpu->available % VIRTIO_GPU_QUEUE_SIZE] = head;
    result = aether_dma_sync(gpu->dma, AVAILABLE_OFFSET, sizeof(*available),
                             AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        gpu->failed = true;
        gpu->requests[slot].active = false;
        if (pinned != 0)
            (void)aether_destroy_handle(pinned);
        return result;
    }
    /* The index is the device's signal that the entry before it is there, so it
     * is published after the entry and never before. */
    atomic_thread_fence(memory_order_release);
    available->index = ++gpu->available;
    result = aether_dma_sync(gpu->dma, AVAILABLE_OFFSET, sizeof(*available),
                             AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK) {
        fail_requests(gpu);
        return result;
    }
    gpu->transport.ops->notify(&gpu->transport, 0);
    return AETHER_OK;
}

int virtio_gpu_submit(struct virtio_gpu *gpu,
                      void (*complete)(void *, int, const void *, uint32_t),
                      void *context, const void *command, uint32_t length,
                      uint32_t type) {
    return submit(gpu, complete, context, command, length, type, 0, 0, 0);
}

int virtio_gpu_submit_memory(struct virtio_gpu *gpu,
                             void (*complete)(void *, int, const void *,
                                              uint32_t),
                             void *context, const void *command,
                             uint32_t length, aether_handle_t memory,
                             uint64_t offset, uint32_t payload, uint32_t type) {
    if (memory == 0)
        return AETHER_INVALID;
    return submit(gpu, complete, context, command, length, type, memory, offset,
                  payload);
}

/* The response a command came back with, or AETHER_FAULT if the device answered
 * something that is not an answer to it. */
static int classify(const struct virtio_gpu_ctrl_hdr *header,
                    uint32_t expected) {
    if (header->type == 0)
        return AETHER_NOT_SUPPORTED;
    if (header->type >= VIRTIO_GPU_RESP_ERR_UNSPEC)
        return AETHER_INVALID;
    if (header->type != expected)
        return AETHER_FAULT;
    return AETHER_OK;
}

int virtio_gpu_poll(struct virtio_gpu *gpu) {
    if (gpu->failed)
        return fail_requests(gpu), AETHER_FAULT;
    /* The device writes completions to the used ring. Reading the interrupt
     * register for each poll can block behind the rendering we just queued.
     * Still check for configuration changes even if the ring stops moving. */
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (gpu->available == gpu->used || now >= gpu->next_config_check) {
        uint32_t pending = gpu->transport.ops->acknowledge(&gpu->transport);
        if ((pending & VIRTIO_INTERRUPT_CONFIG) &&
            (gpu->transport.ops->status(&gpu->transport) &
             (VIRTIO_STATUS_NEEDS_RESET | VIRTIO_STATUS_FAILED)))
            return fail_requests(gpu), AETHER_FAULT;
        gpu->next_config_check = now + CONFIG_CHECK_NS;
    }
    int result =
        aether_dma_sync(gpu->dma, USED_OFFSET, 4096, AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return fail_requests(gpu), result;
    volatile struct used_ring *used = (void *)(gpu->mapping + USED_OFFSET);
    uint16_t end = used->index;
    atomic_thread_fence(memory_order_acquire);
    /* The used ring holds one entry per completed command, so a device that
     * claims more completions than there are slots has lost its place and
     * nothing it says afterwards can be trusted. */
    if ((uint16_t)(end - gpu->used) > VIRTIO_GPU_SLOTS)
        return fail_requests(gpu), AETHER_FAULT;
    while (gpu->used != end) {
        struct used_element element =
            used->entries[gpu->used % VIRTIO_GPU_QUEUE_SIZE];
        if (element.id % 2U != 0U || element.id / 2U >= VIRTIO_GPU_SLOTS)
            return fail_requests(gpu), AETHER_FAULT;
        unsigned int slot = element.id / 2U;
        struct virtio_gpu_request request = gpu->requests[slot];
        if (!request.active)
            return fail_requests(gpu), AETHER_FAULT;
        size_t offset = slot_offset(gpu, slot) + gpu->command_capacity;
        result = aether_dma_sync(gpu->dma, offset, VIRTIO_GPU_RESPONSE_CAPACITY,
                                 AETHER_DMA_FROM_DEVICE);
        if (result != AETHER_OK)
            return fail_requests(gpu), result;
        const struct virtio_gpu_ctrl_hdr *header =
            (const void *)(gpu->mapping + offset);
        uint32_t length = element.length;
        /* An answer never exceeds the room that was given for it, and a
         * completion with no length at all is one the device made up. */
        if (length < sizeof(*header) || length > VIRTIO_GPU_RESPONSE_CAPACITY)
            return fail_requests(gpu), AETHER_FAULT;
        int outcome = classify(header, request.type);
        gpu->requests[slot].active = false;
        ++gpu->used;
        request.complete(request.context, outcome, header, length);
        if (request.memory != 0)
            (void)aether_destroy_handle(request.memory);
    }
    for (unsigned int slot = 0; slot < VIRTIO_GPU_SLOTS; ++slot) {
        if (gpu->requests[slot].active && now >= gpu->requests[slot].deadline)
            return fail_requests(gpu), AETHER_FAULT;
    }
    return AETHER_OK;
}

void virtio_gpu_stop(struct virtio_gpu *gpu) {
    fail_requests(gpu);
    if (gpu->mapping != 0)
        (void)aether_unmap(0, gpu->mapping, pool_size(gpu));
    if (gpu->dma != 0)
        (void)aether_destroy_handle(gpu->dma);
    virtio_transport_close(&gpu->transport);
    gpu->failed = true;
}
