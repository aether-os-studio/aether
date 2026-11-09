#ifndef TEST_NVIDIA_GPU_INFO_H
#define TEST_NVIDIA_GPU_INFO_H
#include <os-interface.h>
typedef struct {
    NvU32 gpu_id;
    struct {
        NvU32 domain;
        NvU8 bus, slot, function;
    } pci_info;
    NvBool needs_numa_setup, is_soc_disp;
    void *os_device_ptr;
} nv_gpu_info_t;
#define NV_MAX_GPUS 32
#endif
