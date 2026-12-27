#ifndef VIRTIO_GPU_CDEV_H
#define VIRTIO_GPU_CDEV_H
#include <aether/types.h>

int virtio_gpu_cdev_start(aether_handle_t bus, aether_handle_t display,
                          uint32_t card);

#endif
