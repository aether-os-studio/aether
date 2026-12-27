#include "device.h"
#include "net.h"
#include <aether/umalloc.h>
#include <aether/string.h>

static int virtio_transmit_fill(void *context, uint32_t length,
                                net_device_fill fill, void *source,
                                void *completion_context,
                                net_device_complete complete) {
    return virtio_net_transmit_fill(context, length, fill, source,
                                    completion_context, complete);
}

static int virtio_poll(void *context) { return virtio_net_poll(context); }

static void virtio_kick(void *context) { virtio_net_kick(context); }

static void virtio_set_rx_callback(void *context,
                                   net_device_rx_callback callback,
                                   void *callback_context) {
    virtio_net_set_rx_callback(context, callback, callback_context);
}

static void virtio_release_rx(void *context, uint16_t slot) {
    virtio_net_release_rx(context, slot);
}

static void virtio_get_info(void *context, struct net_device_info *info) {
    const struct virtio_net *net = context;
    memcpy(info->mac, net->mac, sizeof(info->mac));
    info->mtu = net->mtu;
    info->max_frame = VIRTIO_NET_BUFFER_SIZE - VIRTIO_NET_HDR_SIZE;
    info->link_up = (net->status & VIRTIO_NET_S_LINK_UP) != 0;
    info->rx_capacity = VIRTIO_NET_RX_SLOTS;
    info->rx_retained = net->rx_retained;
}

static void virtio_stop(void *context) { virtio_net_stop(context); }

static void virtio_destroy(void *context) { ufree(context); }

static const struct net_device_ops virtio_ops = {
    .transmit_fill = virtio_transmit_fill,
    .poll = virtio_poll,
    .kick = virtio_kick,
    .set_rx_callback = virtio_set_rx_callback,
    .release_rx = virtio_release_rx,
    .get_info = virtio_get_info,
    .stop = virtio_stop,
    .destroy = virtio_destroy,
};

int virtio_net_device_open(struct net_device *device, aether_handle_t authority,
                           const struct aether_device_info *info) {
    if (info->kind == AETHER_DEVICE_PCI_BAR &&
        !virtio_pci_matches(info, VIRTIO_NET_DEVICE_ID))
        return AETHER_NOT_FOUND;
    if (info->kind != AETHER_DEVICE_PCI_BAR &&
        info->kind != AETHER_DEVICE_VIRTIO_MMIO)
        return AETHER_NOT_FOUND;
    struct virtio_net *net = ucalloc(1, sizeof(*net));
    if (net == NULL)
        return AETHER_NO_MEMORY;
    int result = info->kind == AETHER_DEVICE_PCI_BAR
                     ? virtio_pci_open(&net->transport, authority, info)
                     : virtio_mmio_open(&net->transport, authority, info);
    if (result != AETHER_OK) {
        ufree(net);
        return result == AETHER_NOT_SUPPORTED ? AETHER_NOT_FOUND : result;
    }
    if (net->transport.device_id != VIRTIO_NET_DEVICE_ID) {
        virtio_transport_release(&net->transport);
        ufree(net);
        return AETHER_NOT_FOUND;
    }
    result = virtio_net_start(net);
    if (result != AETHER_OK) {
        virtio_net_stop(net);
        ufree(net);
        return result;
    }
    device->ops = &virtio_ops;
    device->context = net;
    return AETHER_OK;
}
