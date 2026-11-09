#ifndef TEST_NVIDIA_NV_H
#define TEST_NVIDIA_NV_H

#include <os-interface.h>
#include <nv-firmware.h>
#include <nv-dev-printf.h>

typedef struct nv_dma_device nv_dma_device_t;
#define NV_GPU_NUM_BARS 3
#define NV_GPU_BAR_INDEX_REGS 0
#define NV_GPU_BAR_INDEX_FB 1
#define NV_FLAG_CONTROL 0x4
#define NV_FLAG_INITIALIZED 0x1
typedef struct {
    NvU64 cpu_address, size;
    NvU32 offset;
    NvU32 *map;
    volatile NvU8 *map_u;
} nv_aperture_t;
typedef struct nv_state_t {
    struct {
        NvU32 domain;
        NvU8 bus, slot, function;
        NvU16 vendor_id, device_id;
    } pci_info;
    NvU16 subsystem_id, subsystem_vendor;
    NvU32 gpu_id;
    NvS32 cpu_numa_node_id;
    int flags;
    void *handle, *priv, *event_spinlock;
    struct os_work_queue *queue;
    nv_aperture_t bars[NV_GPU_NUM_BARS];
    nv_aperture_t *regs, *fb;
    void *os_state;
    NvU64 dma_mask;
    nv_dma_device_t *dma_dev;
    int rc_timer_enabled;
    void *profiler_context;
} nv_state_t;
#define NV_PCI_DEV_FMT "%04x:%02x:%02x.%x"
#define NV_PCI_DEV_FMT_ARGS(nv)                                                \
    (nv)->pci_info.domain, (nv)->pci_info.bus, (nv)->pci_info.slot,            \
        (nv)->pci_info.function

typedef struct nvidia_stack_s {
    NvU32 size;
    void *top;
    NvU8 stack[12288 - 16] __attribute__((aligned(16)));
} nvidia_stack_t;
typedef struct {
    char *name;
    NvU32 *data;
} nv_parm_t;
NV_STATUS rm_write_registry_dword(nvidia_stack_t *, nv_state_t *, const char *,
                                  NvU32);
NV_STATUS rm_read_registry_dword(nvidia_stack_t *, nv_state_t *, const char *,
                                 NvU32 *);

#define NV_SNAPSHOT_TIMER_HZ 100
typedef struct nv_nano_timer nv_nano_timer_t;
NvBool rm_is_altstack_in_use(void);
void rm_execute_work_item(nvidia_stack_t *, void *);
NV_STATUS rm_run_nano_timer_callback(nvidia_stack_t *, nv_state_t *, void *);
NV_STATUS rm_run_rc_callback(nvidia_stack_t *, nv_state_t *);
void nv_create_nano_timer(nv_state_t *, void *, nv_nano_timer_t **);
void nv_start_nano_timer(nv_state_t *, nv_nano_timer_t *, NvU64);
void nv_cancel_nano_timer(nv_state_t *, nv_nano_timer_t *);
void nv_destroy_nano_timer(nv_state_t *, nv_nano_timer_t *);
int nv_start_rc_timer(nv_state_t *);
int nv_stop_rc_timer(nv_state_t *);
void nv_start_snapshot_timer(void (*)(void *));
void nv_stop_snapshot_timer(void);
void nv_flush_snapshot_timer(void);
NvBool rm_init_rm(nvidia_stack_t *);
typedef enum {
    NV_DYNAMIC_PM_COARSE,
    NV_DYNAMIC_PM_FINE
} nv_dynamic_power_mode_t;
NV_STATUS rm_ref_dynamic_power(nvidia_stack_t *, nv_state_t *,
                               nv_dynamic_power_mode_t);
void rm_unref_dynamic_power(nvidia_stack_t *, nv_state_t *,
                            nv_dynamic_power_mode_t);
NvBool rm_init_adapter(nvidia_stack_t *, nv_state_t *);
void rm_disable_adapter(nvidia_stack_t *, nv_state_t *);
void rm_shutdown_adapter(nvidia_stack_t *, nv_state_t *);
const NvU8 *rm_get_gpu_uuid_raw(nvidia_stack_t *, nv_state_t *);
void rm_request_dnotifier_state(nvidia_stack_t *, nv_state_t *);
void rm_kernel_rmapi_op(nvidia_stack_t *, void *);
NV_STATUS rm_set_external_kernel_client_count(nvidia_stack_t *, nv_state_t *,
                                              NvBool);
NV_STATUS rm_gpu_handle_mmu_faults(nvidia_stack_t *, nv_state_t *, NvU32 *);
NvBool rm_isr(nvidia_stack_t *, nv_state_t *, NvU32 *);
void rm_isr_bh(nvidia_stack_t *, nv_state_t *);
void rm_isr_bh_unlocked(nvidia_stack_t *, nv_state_t *);
void rm_shutdown_rm(nvidia_stack_t *);
NvBool rm_init_event_locks(nvidia_stack_t *, nv_state_t *);
void rm_destroy_event_locks(nvidia_stack_t *, nv_state_t *);
NvBool rm_is_supported_pci_device(NvU8, NvU8, NvU16, NvU16, NvU16, NvU16,
                                  NvBool);
NvBool rm_wait_for_bar_firewall(nvidia_stack_t *, NvU32, NvU8, NvU8, NvU8,
                                NvU16, NvU16);
NV_STATUS rm_is_supported_device(nvidia_stack_t *, nv_state_t *);
NvBool rm_init_private_state(nvidia_stack_t *, nv_state_t *);
void rm_free_private_state(nvidia_stack_t *, nv_state_t *);
void rm_set_rm_firmware_requested(nvidia_stack_t *, nv_state_t *);
void rm_notify_gpu_addition(nvidia_stack_t *, nv_state_t *);
void rm_notify_gpu_removal(nvidia_stack_t *, nv_state_t *);
nv_state_t *nv_get_ctl_state(void);
nv_state_t *nv_get_adapter_state(NvU32, NvU8, NvU8);

#endif
