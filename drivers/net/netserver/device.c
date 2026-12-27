#include "device.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <net/virtio-net/device.h>

int net_device_open(struct net_device *device, aether_handle_t authority,
                    const struct aether_device_info *info) {
    if (device == NULL || info == NULL)
        return AETHER_INVALID;
    memset(device, 0, sizeof(*device));
    typedef int (*backend_open)(struct net_device *, aether_handle_t,
                                const struct aether_device_info *);
    static const backend_open backends[] = {virtio_net_device_open};
    for (size_t index = 0; index < sizeof(backends) / sizeof(backends[0]);
         ++index) {
        int result = backends[index](device, authority, info);
        if (result == AETHER_BUSY) {
            /* Another driver's probe can briefly leave the DMA domain in
             * reset. Retry this record without reopening earlier interfaces. */
            int64_t deadline =
                aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
            do {
                (void)aether_yield();
                if (aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                    return AETHER_TIMED_OUT;
                result = backends[index](device, authority, info);
            } while (result == AETHER_BUSY);
        }
        if (result != AETHER_NOT_FOUND)
            return result;
    }
    return AETHER_NOT_FOUND;
}

/* stop may itself invoke callbacks which return RX buffers. Defer freeing
 * backend storage until stop has unwound, even if the last one was returned. */
static void release_stopped(struct net_device *device) {
    if (!device->stopped || device->stopping)
        return;
    struct net_device_info info;
    device->ops->get_info(device->context, &info);
    if (info.rx_retained != 0)
        return;
    device->ops->destroy(device->context);
    device->ops = NULL;
    device->context = NULL;
}

int net_device_transmit_fill(struct net_device *device, uint32_t length,
                             net_device_fill fill, void *source, void *context,
                             net_device_complete complete) {
    if (device == NULL || device->ops == NULL || device->failed)
        return AETHER_CLOSED;
    return device->ops->transmit_fill(device->context, length, fill, source,
                                      context, complete);
}

int net_device_poll(struct net_device *device) {
    if (device == NULL || device->ops == NULL || device->failed)
        return device == NULL ? AETHER_INVALID : AETHER_CLOSED;
    int result = device->ops->poll(device->context);
    if (result != AETHER_OK)
        device->failed = true;
    return result;
}

void net_device_kick(struct net_device *device) {
    if (device != NULL && device->ops != NULL && !device->failed)
        device->ops->kick(device->context);
}

void net_device_set_rx_callback(struct net_device *device,
                                net_device_rx_callback callback,
                                void *context) {
    if (device != NULL && device->ops != NULL)
        device->ops->set_rx_callback(device->context, callback, context);
}

void net_device_release_rx(struct net_device *device, uint16_t slot) {
    if (device != NULL && device->ops != NULL) {
        device->ops->release_rx(device->context, slot);
        release_stopped(device);
    }
}

void net_device_get_info(const struct net_device *device,
                         struct net_device_info *info) {
    if (info == NULL)
        return;
    memset(info, 0, sizeof(*info));
    if (device == NULL || device->ops == NULL)
        return;
    device->ops->get_info(device->context, info);
}

int net_device_ready(const struct net_device *device) {
    if (device == NULL || device->ops == NULL || device->failed)
        return AETHER_CLOSED;
    return device->ops->ready == NULL ? AETHER_OK
                                      : device->ops->ready(device->context);
}

void net_device_stop(struct net_device *device) {
    if (device == NULL || device->ops == NULL || device->stopped)
        return;
    device->failed = true;
    device->stopped = true;
    device->stopping = true;
    device->ops->stop(device->context);
    device->stopping = false;
    release_stopped(device);
}
