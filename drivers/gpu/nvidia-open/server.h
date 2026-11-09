#ifndef AETHER_NVIDIA_SERVER_H
#define AETHER_NVIDIA_SERVER_H

#include "rm.h"
#include <cdev-server.h>

/* The GPUs this server probed, indexed by their character-device minor. */
extern struct nvidia_device **nvidia_gpus;
extern size_t nvidia_gpu_count;

struct nvidia_device *nvidia_device_of(const nv_state_t *nv);

/* The nvidia character devices: one per GPU, nvidiactl, nvidia-modeset. */
extern const struct cdev_ops nvidia_chardev_ops;

/* Whether a modeset client opened through KAPI or a user file. */
void nvidia_modeset_ready(struct cdev_file *file, bool available);

/* Whether the caller's fd is one of these character devices. */
bool nvidia_fd_is_chardev(int fd);

/* DRM on top of NVKMS, served as major 226. */
extern const struct cdev_ops nvidia_drm_ops;
int nvidia_drm_init(void);

/* A minimal display service so posix publishes the card nodes. */
int nvidia_display_publish(aether_handle_t bus);
/* The card number posix gives the first GPU, or UINT32_MAX before then. */
extern uint32_t nvidia_display_number;

#endif
