#ifndef AETHER_NVIDIA_RM_H
#define AETHER_NVIDIA_RM_H

#include "memory.h"
#include <aether/lock.h>
#include <nv.h>
#include <nv-gpu-info.h>

struct nvidia_adapter;

struct nvidia_device {
    struct nvidia_bus bus;
    struct nv_dma_device dma;
    nv_state_t nv;
    nvidia_stack_t *stack;
    struct nvidia_device *next;
    struct ulock adapter_lock;
    struct nvidia_adapter *adapter;
    size_t adapter_users;
    atomic_size_t references;
    NvU16 command;
    bool module, configured, event_locks, private_state, listed, closing;
};

NV_STATUS nvidia_rm_open(struct nvidia_device **out, aether_handle_t authority,
                         const struct aether_device_info *info);
NV_STATUS nvidia_rm_module_get(void);
void nvidia_rm_module_put(void);
void nvidia_rm_close(struct nvidia_device *device);
struct nvidia_device *nvidia_rm_get(NvU32 gpu_id);
void nvidia_rm_put(struct nvidia_device *device);
NvU32 nvidia_rm_enumerate(nv_gpu_info_t *info);
NV_STATUS nvidia_adapter_open(struct nvidia_device *device);
void nvidia_adapter_close(struct nvidia_device *device);

#endif
