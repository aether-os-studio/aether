#include "transport.h"
#include <aether/syscall.h>
#include <aether/umalloc.h>

int virtio_reset(struct virtio_transport *transport) {
    transport->ops->set_status(transport, 0);
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
    while (transport->ops->status(transport) != 0) {
        if (aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;
        (void)aether_yield();
    }
    return AETHER_OK;
}

void virtio_transport_release(struct virtio_transport *transport) {
    if (transport->device == 0)
        return;
    for (size_t index = 0; index < transport->window_count; ++index) {
        const struct virtio_window *window = &transport->windows[index];
        if (window->size != 0)
            (void)aether_unmap(0, window->address, window->size);
        (void)aether_destroy_handle(window->device);
    }
    ufree((void *)transport->queue_notify);
    *transport = (struct virtio_transport){0};
}

void virtio_transport_close(struct virtio_transport *transport) {
    if (transport->device == 0)
        return;
    if (transport->ops != NULL)
        (void)virtio_reset(transport);
    virtio_transport_release(transport);
}
