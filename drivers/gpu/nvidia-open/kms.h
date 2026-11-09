#ifndef AETHER_NVIDIA_KMS_H
#define AETHER_NVIDIA_KMS_H

#include <aether/lock.h>
#include <stdbool.h>
#include <stddef.h>
#include <nv.h>
#include <nvkms-kapi.h>

extern struct ulock nvidia_kms_lock;
NV_STATUS nvidia_kms_timers_init(void);
void nvidia_kms_timers_shutdown(void);
NV_STATUS nvidia_kms_get(const struct NvKmsKapiFunctionsTable **out);
void nvidia_kms_put(void);

struct cdev_file;
struct nvkms_per_open *nvidia_kms_open_user(struct cdev_file *file);
bool nvidia_kms_ioctl_user(struct nvkms_per_open *open, NvU32 command,
                           NvU64 address, size_t size);
void nvidia_kms_close_user(struct nvkms_per_open *open);

#endif
