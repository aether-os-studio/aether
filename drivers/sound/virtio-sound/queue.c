#include <aether/ddi.h>
#include "queue.h"
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

struct vsnd_descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};
struct vsnd_available {
    uint16_t flags, index;
    uint16_t entries[];
};
struct vsnd_used_element {
    uint32_t id, length;
};
struct vsnd_used {
    uint16_t flags, index;
    struct vsnd_used_element entries[];
};

static void memory_close(struct vsnd_memory *memory) {
    if (memory->address)
        (void)aether_unmap(0, memory->address, memory->size);
    if (memory->handle)
        (void)aether_destroy_handle(memory->handle);
    *memory = (struct vsnd_memory){0};
}

static int memory_open(struct vsnd_memory *memory, aether_handle_t device,
                       size_t size) {
    if (size > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return AETHER_LIMIT;
    size =
        (size + (size_t)AETHER_PAGE_SIZE - 1) & ~((size_t)AETHER_PAGE_SIZE - 1);
    int64_t handle = ddi_dma_create(device, size);
    if (handle < 0)
        return (int)handle;
    struct vsnd_memory made = {.handle = (aether_handle_t)handle, .size = size};
    struct aether_dma_info info;
    int result = aether_dma_info(made.handle, &info);
    if (result == AETHER_OK && info.size < size)
        result = AETHER_FAULT;
    if (result != AETHER_OK) {
        memory_close(&made);
        return result;
    }
    int64_t address = aether_map_any(0, made.handle, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        memory_close(&made);
        return (int)address;
    }
    made.address = (uintptr_t)address;
    made.physical = info.address;
    memset((void *)made.address, 0, size);
    memory_close(memory);
    *memory = made;
    return AETHER_OK;
}

static int synchronize(struct vsnd_queue *queue, struct vsnd_memory *memory,
                       size_t offset, size_t size, uint32_t direction) {
    return queue->transport->dma_coherent
               ? AETHER_OK
               : aether_dma_sync(memory->handle, offset, size, direction);
}

static void log_bad_completion(uint32_t id, uint32_t length, uint32_t minimum,
                               uint32_t maximum) {
    char line[112];
    int written =
        usnprintf(line, sizeof(line),
                  "virtio-sound: completion id=%u length=%u range=%u..%u\n", id,
                  length, minimum, maximum);
    if (written > 0)
        (void)aether_log_print(AETHER_LOG_INFO, line,
                               (size_t)written < sizeof(line)
                                   ? (size_t)written
                                   : sizeof(line) - 1);
}

int vsnd_queue_open(struct vsnd_queue *queue,
                    struct virtio_transport *transport, uint16_t index) {
    *queue = (struct vsnd_queue){.transport = transport, .index = index};
    if (!transport->ops->queue_size)
        return AETHER_NOT_SUPPORTED;
    uint16_t size = transport->ops->queue_size(transport, index);
    /* Split virtqueues have a power-of-two size, at most 32768. */
    if (size < 2 || size > 32768U || (size & (size - 1U)))
        return AETHER_NOT_SUPPORTED;
    queue->size = size;
    queue->requests = ucalloc(size / 2U, sizeof(*queue->requests));
    if (!queue->requests)
        return AETHER_NO_MEMORY;
    size_t page = (size_t)AETHER_PAGE_SIZE;
    queue->available_offset =
        ((size_t)size * sizeof(struct vsnd_descriptor) + page - 1) &
        ~(page - 1);
    queue->used_offset =
        (queue->available_offset + 6 + (size_t)size * 2 + page - 1) &
        ~(page - 1);
    size_t bytes = queue->used_offset + 6 + (size_t)size * 8;
    int result = memory_open(&queue->ring, transport->device, bytes);
    if (result != AETHER_OK)
        return result;
    struct vsnd_available *available =
        (void *)(queue->ring.address + queue->available_offset);
    available->flags =
        1; /* Poll completion rings; do not request interrupts. */
    result = synchronize(queue, &queue->ring, 0, queue->ring.size,
                         AETHER_DMA_BIDIRECTIONAL);
    if (result != AETHER_OK)
        return result;
    atomic_thread_fence(memory_order_release);
    return transport->ops->queue(transport, index, size, queue->ring.physical,
                                 queue->ring.physical + queue->available_offset,
                                 queue->ring.physical + queue->used_offset);
}

int vsnd_queue_submit(struct vsnd_queue *queue, const void *request,
                      uint32_t readable, uint32_t writable, uint32_t minimum,
                      uint64_t deadline, vsnd_complete complete,
                      void *context) {
    if (queue->failed)
        return AETHER_CLOSED;
    if (!complete || (readable && !request) || readable > SIZE_MAX - writable ||
        (writable && minimum > writable))
        return AETHER_INVALID;
    size_t slot;
    for (slot = 0; slot < queue->size / 2U; ++slot)
        if (!queue->requests[slot].active)
            break;
    if (slot == queue->size / 2U)
        return AETHER_BUSY;
    struct vsnd_request *pending = &queue->requests[slot];
    size_t bytes = (size_t)readable + writable;
    if (pending->memory.size < bytes) {
        int result =
            memory_open(&pending->memory, queue->transport->device, bytes);
        if (result != AETHER_OK)
            return result;
    }
    if (readable)
        memcpy((void *)pending->memory.address, request, readable);
    memset((void *)(pending->memory.address + readable), 0, writable);
    struct vsnd_descriptor *descriptors = (void *)queue->ring.address;
    uint16_t head = (uint16_t)(slot * 2);
    if (readable) {
        descriptors[head] = (struct vsnd_descriptor){
            pending->memory.physical, readable, 1, (uint16_t)(head + 1)};
    }
    if (writable)
        descriptors[head + (readable != 0)] = (struct vsnd_descriptor){
            pending->memory.physical + readable, writable, 2, 0};
    struct vsnd_available *available =
        (void *)(queue->ring.address + queue->available_offset);
    available->entries[queue->available % queue->size] = head;
    int result = synchronize(queue, &pending->memory, 0, bytes,
                             AETHER_DMA_BIDIRECTIONAL);
    if (result == AETHER_OK)
        result = synchronize(queue, &queue->ring, 0, queue->used_offset,
                             AETHER_DMA_TO_DEVICE);
    if (result != AETHER_OK)
        return result;
    pending->complete = complete;
    pending->context = context;
    pending->readable = readable;
    pending->writable = writable;
    pending->minimum = minimum;
    pending->deadline = deadline;
    pending->active = true;
    ++queue->pending;
    atomic_thread_fence(memory_order_release);
    available->index = ++queue->available;
    result = synchronize(queue, &queue->ring, queue->available_offset,
                         queue->used_offset - queue->available_offset,
                         AETHER_DMA_TO_DEVICE);
    /* Publication may already have reached the device. Complete asynchronously
     * through reset, never let a caller reclaim memory on this path. */
    if (result != AETHER_OK)
        queue->failed = true;
    atomic_thread_fence(memory_order_seq_cst);
    queue->transport->ops->notify(queue->transport, queue->index);
    return AETHER_OK;
}

int vsnd_queue_poll(struct vsnd_queue *queue) {
    if (queue->failed)
        return AETHER_FAULT;
    if (!queue->pending)
        return AETHER_OK;
    int result = synchronize(queue, &queue->ring, queue->used_offset,
                             queue->ring.size - queue->used_offset,
                             AETHER_DMA_FROM_DEVICE);
    if (result != AETHER_OK)
        return result;
    const volatile struct vsnd_used *used =
        (const void *)(queue->ring.address + queue->used_offset);
    uint16_t end = used->index;
    atomic_thread_fence(memory_order_acquire);
    if ((uint16_t)(end - queue->used) > queue->pending) {
        log_bad_completion(UINT32_MAX, end, (uint32_t)queue->pending,
                           queue->size);
        return AETHER_FAULT;
    }
    while (queue->used != end) {
        struct vsnd_used_element element =
            used->entries[queue->used % queue->size];
        if ((element.id & 1U) || element.id >= queue->size) {
            log_bad_completion(element.id, element.length, 0, queue->size);
            return AETHER_FAULT;
        }
        struct vsnd_request *pending = &queue->requests[element.id / 2];
        if (!pending->active || element.length < pending->minimum ||
            element.length > pending->writable) {
            log_bad_completion(element.id, element.length, pending->minimum,
                               pending->writable);
            return AETHER_FAULT;
        }
        result = synchronize(queue, &pending->memory, 0,
                             (size_t)pending->readable + pending->writable,
                             AETHER_DMA_FROM_DEVICE);
        if (result != AETHER_OK)
            return result;
        vsnd_complete complete = pending->complete;
        void *context = pending->context;
        const void *reply =
            (const void *)(pending->memory.address + pending->readable);
        pending->active = false;
        --queue->pending;
        ++queue->used;
        complete(context, AETHER_OK, reply, element.length);
    }
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    for (size_t slot = 0; slot < queue->size / 2U; ++slot) {
        const struct vsnd_request *pending = &queue->requests[slot];
        if (pending->active && pending->deadline && now >= pending->deadline)
            return AETHER_TIMED_OUT;
    }
    return AETHER_OK;
}

void vsnd_queue_cancel(struct vsnd_queue *queue, int error) {
    queue->failed = true;
    for (size_t slot = 0; slot < queue->size / 2U; ++slot) {
        struct vsnd_request *pending = &queue->requests[slot];
        if (!pending->active)
            continue;
        pending->active = false;
        --queue->pending;
        pending->complete(pending->context, error, NULL, 0);
    }
}

void vsnd_queue_close(struct vsnd_queue *queue) {
    if (queue->requests) {
        for (size_t slot = 0; slot < queue->size / 2U; ++slot)
            memory_close(&queue->requests[slot].memory);
        ufree(queue->requests);
    }
    memory_close(&queue->ring);
    *queue = (struct vsnd_queue){0};
}
