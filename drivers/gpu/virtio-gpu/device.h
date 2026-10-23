#ifndef AETHER_VIRTIO_GPU_DEVICE_H
#define AETHER_VIRTIO_GPU_DEVICE_H

#include <gpu/display/device.h>

/* A nonmatching record is released without resetting somebody else's device.
 * On failure no backend state or device authority remains allocated. */
int virtio_display_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info);

#endif
