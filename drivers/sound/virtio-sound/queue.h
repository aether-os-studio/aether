#ifndef AETHER_VSND_QUEUE_H
#define AETHER_VSND_QUEUE_H

#include <virtio/transport.h>

struct vsnd_memory {
    aether_handle_t handle;
    uintptr_t address;
    uint64_t physical;
    size_t size;
};

typedef void (*vsnd_complete)(void *context, int result, const void *reply,
                              uint32_t length);

struct vsnd_request {
    struct vsnd_memory memory;
    vsnd_complete complete;
    void *context;
    uint32_t readable, writable, minimum;
    uint64_t deadline;
    bool active;
};

struct vsnd_queue {
    struct virtio_transport *transport;
    struct vsnd_memory ring;
    struct vsnd_request *requests;
    size_t available_offset, used_offset;
    uint16_t index, size, available, used;
    size_t pending;
    bool failed;
};

int vsnd_queue_open(struct vsnd_queue *queue,
                    struct virtio_transport *transport, uint16_t index);
int vsnd_queue_submit(struct vsnd_queue *queue, const void *request,
                      uint32_t readable, uint32_t writable, uint32_t minimum,
                      uint64_t deadline, vsnd_complete complete, void *context);
int vsnd_queue_poll(struct vsnd_queue *queue);
/* Stop device DMA before cancelling or freeing queue memory. */
void vsnd_queue_cancel(struct vsnd_queue *queue, int error);
void vsnd_queue_close(struct vsnd_queue *queue);

#endif
