#ifndef AETHER_VIRTIO_NET_DEVICE_H
#define AETHER_VIRTIO_NET_DEVICE_H
#include <net/netserver/device.h>
int virtio_net_device_open(struct net_device *device, aether_handle_t authority,
                           const struct aether_device_info *info);
#endif
