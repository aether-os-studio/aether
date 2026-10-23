#ifndef AETHER_VIRTIO_BLOCK_DEVICE_H
#define AETHER_VIRTIO_BLOCK_DEVICE_H
#include <block/blockserver/device.h>
int virtio_block_open(struct block_device *device, aether_handle_t authority,
                      const struct aether_device_info *info);
#endif
