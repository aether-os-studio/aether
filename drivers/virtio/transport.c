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
    for (size_t i = 0; i < transport->window_count; ++i)
        ddi_unmap_region(&transport->windows[i]);
    ufree(transport->windows);
    ufree((void *)transport->queue_notify);
    *transport = (struct virtio_transport){0};
}

void virtio_transport_close(struct virtio_transport *transport) {
    if (transport->device && transport->ops)
        (void)virtio_reset(transport);
    virtio_transport_release(transport);
}
