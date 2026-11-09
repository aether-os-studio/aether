#include "server.h"

#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <export_nvswitch.h>
#include <nv.h>
#include <os-interface.h>

/* What the Linux interface layer does with ACPI, Tegra SoCs, NUMA onlining,
 * pinned user pages and NVSwitch has no counterpart here yet. */

/* --- ACPI ------------------------------------------------------------------
 */

NV_STATUS NV_API_CALL nv_acpi_d3cold_dsm_for_upstream_port(
    nv_state_t *nv, NvU8 *guid, NvU32 revision, NvU32 function, NvU32 *data) {
    (void)nv, (void)guid, (void)revision, (void)function, (void)data;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_acpi_ddc_method(nv_state_t *nv, void *edid,
                                         NvU32 *size, NvBool lcd) {
    (void)nv, (void)edid, (void)size, (void)lcd;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_acpi_dod_method(nv_state_t *nv, NvU32 *output,
                                         NvU32 *size) {
    (void)nv, (void)output, (void)size;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_acpi_dsm_method(nv_state_t *nv, NvU8 *guid,
                                         NvU32 revision, NvBool user,
                                         NvU32 function, void *input,
                                         NvU16 input_size, NvU32 *output_status,
                                         void *output, NvU16 *output_size) {
    (void)nv, (void)guid, (void)revision, (void)user, (void)function;
    (void)input, (void)input_size, (void)output_status, (void)output;
    (void)output_size;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_acpi_get_powersource(NvU32 *ac_plugged) {
    if (ac_plugged != NULL)
        *ac_plugged = 1;
    return NV_ERR_NOT_SUPPORTED;
}

NvBool NV_API_CALL nv_acpi_is_battery_present(void) { return NV_FALSE; }

void NV_API_CALL nv_acpi_methods_init(NvU32 *handles_present) {
    if (handles_present != NULL)
        *handles_present = 0;
}

void NV_API_CALL nv_acpi_methods_uninit(void) {}

NV_STATUS NV_API_CALL nv_acpi_mux_method(nv_state_t *nv, NvU32 *data, NvU32 id,
                                         const char *method) {
    (void)nv, (void)data, (void)id, (void)method;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_acpi_rom_method(nv_state_t *nv, NvU32 *input,
                                         NvU32 *output) {
    (void)nv, (void)input, (void)output;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_get_acpi_rsdp_from_uefi(NvU32 *address) {
    (void)address;
    return NV_ERR_NOT_SUPPORTED;
}

NvBool NV_API_CALL nv_is_chassis_notebook(void) { return NV_FALSE; }

/* --- Power management ------------------------------------------------------
 */

void NV_API_CALL nv_allow_runtime_suspend(nv_state_t *nv) { (void)nv; }
void NV_API_CALL nv_disallow_runtime_suspend(nv_state_t *nv) { (void)nv; }
void NV_API_CALL nv_audio_dynamic_power(nv_state_t *nv) { (void)nv; }
void NV_API_CALL nv_idle_holdoff(nv_state_t *nv) { (void)nv; }

NvBool NV_API_CALL nv_dynamic_power_available(nv_state_t *nv) {
    (void)nv;
    return NV_FALSE;
}

NV_STATUS NV_API_CALL nv_indicate_idle(nv_state_t *nv) {
    (void)nv;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_indicate_not_idle(nv_state_t *nv) {
    (void)nv;
    return NV_OK;
}

NvBool NV_API_CALL nv_s2idle_pm_configured(void) { return NV_FALSE; }
NvBool NV_API_CALL nv_platform_supports_s0ix(void) { return NV_FALSE; }

/* --- User mappings ---------------------------------------------------------
 */

/* Mappings are never revoked: a mapped BAR stays valid while RM runs. */
static struct ulock mmap_lock = ULOCK_INITIALIZER;

void NV_API_CALL nv_acquire_mmap_lock(nv_state_t *nv) {
    (void)nv;
    ulock_lock(&mmap_lock);
}

void NV_API_CALL nv_release_mmap_lock(nv_state_t *nv) {
    (void)nv;
    ulock_unlock(&mmap_lock);
}

NvBool NV_API_CALL nv_get_all_mappings_revoked_locked(nv_state_t *nv) {
    (void)nv;
    return NV_TRUE;
}

void NV_API_CALL nv_set_safe_to_mmap_locked(nv_state_t *nv, NvBool safe) {
    (void)nv, (void)safe;
}

NV_STATUS NV_API_CALL nv_revoke_gpu_mappings(nv_state_t *nv) {
    (void)nv;
    return NV_ERR_NOT_SUPPORTED;
}

NvBool NV_API_CALL nv_is_gpu_accessible(nv_state_t *nv) {
    (void)nv;
    return NV_TRUE;
}

NvBool NV_API_CALL nv_match_gpu_os_info(nv_state_t *nv, void *os_info) {
    return nv->os_state == os_info;
}

/* --- Memory registration ---------------------------------------------------
 */

NV_STATUS NV_API_CALL nv_alias_pages(nv_state_t *nv, NvU32 count,
                                     NvU64 page_size, NvU32 contiguous,
                                     NvU32 cache, NvU64 guest_id,
                                     NvU64 *addresses, NvBool carveout,
                                     void **private) {
    (void)nv, (void)count, (void)page_size, (void)contiguous, (void)cache;
    (void)guest_id, (void)addresses, (void)carveout, (void)private;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_register_user_pages(nv_state_t *nv, NvU64 count,
                                             NvU64 *addresses, void *pages,
                                             void **private,
                                             NvBool unencrypted) {
    (void)nv, (void)count, (void)addresses, (void)pages, (void)private;
    (void)unencrypted;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_unregister_user_pages(nv_state_t *nv, NvU64 count,
                                          void **pages, void **private) {
    (void)nv, (void)count, (void)pages, (void)private;
}

NV_STATUS NV_API_CALL nv_register_phys_pages(nv_state_t *nv, NvU64 *addresses,
                                             NvU64 count, NvU32 cache,
                                             void **private) {
    (void)nv, (void)addresses, (void)count, (void)cache, (void)private;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_unregister_phys_pages(nv_state_t *nv, void *private) {
    (void)nv, (void)private;
}

NV_STATUS NV_API_CALL nv_register_sgt(nv_state_t *nv, NvU64 *addresses,
                                      NvU64 count, NvU32 cache, void **private,
                                      struct sg_table *table, void *object,
                                      NvBool imported) {
    (void)nv, (void)addresses, (void)count, (void)cache, (void)private;
    (void)table, (void)object, (void)imported;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_unregister_sgt(nv_state_t *nv, struct sg_table **table,
                                   void **object, void *private) {
    (void)nv, (void)table, (void)object, (void)private;
}

NV_STATUS NV_API_CALL nv_register_peer_io_mem(nv_state_t *nv, NvU64 *addresses,
                                              NvU64 count, void **private) {
    (void)nv, (void)addresses, (void)count, (void)private;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_unregister_peer_io_mem(nv_state_t *nv, void *private) {
    (void)nv, (void)private;
}

NV_STATUS NV_API_CALL os_lock_user_pages(void *address, NvU64 count,
                                         void **pages, NvU32 flags) {
    (void)address, (void)count, (void)pages, (void)flags;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_unlock_user_pages(NvU64 count, void *pages,
                                           NvU32 flags) {
    (void)count, (void)pages, (void)flags;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_lookup_user_io_memory(void *address, NvU64 count,
                                               NvU64 **pages) {
    (void)address, (void)count, (void)pages;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_get_page(NvU64 address) {
    (void)address;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_put_page(NvU64 address) {
    (void)address;
    return NV_ERR_NOT_SUPPORTED;
}

NvU32 NV_API_CALL os_get_page_refcount(NvU64 address) {
    (void)address;
    return 1;
}

NvU32 NV_API_CALL os_count_tail_pages(NvU64 address) {
    (void)address;
    return 0;
}

NV_STATUS NV_API_CALL os_alloc_pages_node(NvS32 node, NvU32 order, NvU32 flags,
                                          NvU64 *address) {
    (void)node, (void)order, (void)flags, (void)address;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_offline_page_at_address(NvU64 address) {
    (void)address;
    return NV_ERR_NOT_SUPPORTED;
}

/* --- DMA -------------------------------------------------------------------
 */

/* Without an IOMMU between them, a BAR is reached at its own address. */
NV_STATUS NV_API_CALL nv_dma_map_mmio(nv_dma_device_t *device, NvU64 count,
                                      NvU64 *address) {
    (void)device, (void)count;
    return address != NULL ? NV_OK : NV_ERR_INVALID_ARGUMENT;
}

void NV_API_CALL nv_dma_unmap_mmio(nv_dma_device_t *device, NvU64 count,
                                   NvU64 address) {
    (void)device, (void)count, (void)address;
}

NV_STATUS NV_API_CALL nv_dma_map_peer(nv_dma_device_t *device,
                                      nv_dma_device_t *peer, NvU8 bar,
                                      NvU64 count, NvU64 *address) {
    (void)device, (void)peer, (void)bar, (void)count, (void)address;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_unmap_peer(nv_dma_device_t *device, NvU64 count,
                                   NvU64 address) {
    (void)device, (void)count, (void)address;
}

void NV_API_CALL nv_dma_cache_invalidate(nv_dma_device_t *device,
                                         void *private) {
    (void)device, (void)private;
}

NV_STATUS NV_API_CALL nv_dma_import_dma_buf(nv_dma_device_t *device,
                                            struct dma_buf *buffer,
                                            NvBool read_only, NvU32 *size,
                                            struct sg_table **table,
                                            nv_dma_buf_t **import) {
    (void)device, (void)buffer, (void)read_only, (void)size, (void)table;
    (void)import;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_dma_import_from_fd(nv_dma_device_t *device, NvS32 fd,
                                            NvBool read_only, NvU32 *size,
                                            struct sg_table **table,
                                            nv_dma_buf_t **import) {
    (void)device, (void)fd, (void)read_only, (void)size, (void)table;
    (void)import;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_release_dma_buf(nv_dma_buf_t *import) { (void)import; }

NV_STATUS NV_API_CALL nv_dma_import_sgt(nv_dma_device_t *device,
                                        struct sg_table *table,
                                        struct drm_gem_object *object) {
    (void)device, (void)table, (void)object;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_release_sgt(struct sg_table *table,
                                    struct drm_gem_object *object) {
    (void)table, (void)object;
}

void *NV_API_CALL nv_dma_get_dev_pagemap(NvU64 address) {
    (void)address;
    return NULL;
}

void NV_API_CALL nv_dma_put_dev_pagemap(void *pagemap) { (void)pagemap; }

NV_STATUS NV_API_CALL nv_dma_init_sysmem_window_for_fabric_access(
    nv_state_t *nv, NvU64 base, NvU64 *start, NvU64 *size, NvBool *enabled) {
    (void)nv, (void)base, (void)start, (void)size;
    if (enabled != NULL)
        *enabled = NV_FALSE;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_dma_destroy_sysmem_window_for_fabric_access(nv_state_t *nv,
                                                                NvU64 start,
                                                                NvU64 size) {
    (void)nv, (void)start, (void)size;
}

NvBool NV_API_CALL nv_grdma_pci_topology_supported(nv_state_t *nv,
                                                   nv_dma_device_t *device) {
    (void)nv, (void)device;
    return NV_FALSE;
}

void NV_API_CALL nv_flush_coherent_cpu_cache_range(nv_state_t *nv,
                                                   NvU64 address, NvU64 size) {
    (void)nv, (void)address, (void)size;
}

NV_STATUS NV_API_CALL os_flush_cpu_cache_all(void) {
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_flush_user_cache(void) { return NV_ERR_NOT_SUPPORTED; }

/* --- Device memory and topology ------------------------------------------- */

NV_STATUS NV_API_CALL nv_get_device_memory_config(
    nv_state_t *nv, NvU64 *address_sys, NvU64 *address_guest,
    NvU64 *address_width, NvU64 *granularity, NvU32 *bits, NvS32 *node) {
    (void)nv, (void)address_sys, (void)address_guest, (void)address_width;
    (void)granularity, (void)bits;
    if (node != NULL)
        *node = -1;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_get_egm_info(nv_state_t *nv, NvU64 *address,
                                      NvU64 *size, NvS32 *node) {
    (void)nv, (void)address, (void)size, (void)node;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_pci_cxl_set_caching(nv_state_t *nv, NvBool enabled) {
    (void)nv, (void)enabled;
}

NV_STATUS NV_API_CALL nv_pci_read_gpu_pdi_from_dvsec(nv_state_t *nv,
                                                     NvU64 *pdi) {
    (void)nv, (void)pdi;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL
os_enable_pci_req_atomics(void *handle, enum os_pci_req_atomics_type type) {
    (void)handle, (void)type;
    return NV_ERR_NOT_SUPPORTED;
}

NvBool NV_API_CALL os_is_bif_reset_supported(void *handle) {
    (void)handle;
    return NV_FALSE;
}

void NV_API_CALL os_pci_remove(void *handle) { (void)handle; }

NvBool NV_API_CALL os_is_nvswitch_present(void) { return NV_FALSE; }

NvBool NV_API_CALL os_is_efi_enabled(void) { return NV_TRUE; }

NvU64 NV_API_CALL os_get_cpu_frequency(void) { return 2000; }

NV_STATUS NV_API_CALL os_numa_memblock_size(NvU64 *size) {
    (void)size;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_numa_add_gpu_memory(void *handle, NvU64 offset,
                                             NvU64 size, NvU32 *node) {
    (void)handle, (void)offset, (void)size, (void)node;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_numa_remove_gpu_memory(void *handle, NvU64 offset,
                                                NvU64 size, NvU32 node) {
    (void)handle, (void)offset, (void)size, (void)node;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_get_numa_node_memory_usage(NvS32 node, NvU64 *free,
                                                    NvU64 *total) {
    (void)node, (void)free, (void)total;
    return NV_ERR_NOT_SUPPORTED;
}

/* --- Interrupts, I2C, UVM --------------------------------------------------
 */

nv_soc_irq_type_t NV_API_CALL nv_get_current_irq_type(nv_state_t *nv) {
    (void)nv;
    return NV_SOC_IRQ_INVALID_TYPE;
}

void NV_API_CALL nv_control_soc_irqs(nv_state_t *nv, NvBool enable) {
    (void)nv, (void)enable;
}

void *NV_API_CALL nv_i2c_add_adapter(nv_state_t *nv, NvU32 port) {
    (void)nv, (void)port;
    return NULL;
}

void NV_API_CALL nv_i2c_del_adapter(nv_state_t *nv, void *adapter) {
    (void)nv, (void)adapter;
}

void NV_API_CALL nv_schedule_uvm_isr(nv_state_t *nv) { (void)nv; }

NV_STATUS NV_API_CALL nv_schedule_uvm_drain_p2p(NvU8 *uuid) {
    (void)uuid;
    return NV_OK;
}

void NV_API_CALL nv_schedule_uvm_resume_p2p(NvU8 *uuid) { (void)uuid; }

NV_STATUS NV_API_CALL os_inject_vgx_msi(NvU16 guest, NvU64 address,
                                        NvU32 data) {
    (void)guest, (void)address, (void)data;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_call_vgpu_vfio(void *arguments, NvU32 command) {
    (void)arguments, (void)command;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_iommu_sva_bind(void *argument, void **handle,
                                        NvU32 *pasid) {
    (void)argument, (void)handle, (void)pasid;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL os_iommu_sva_unbind(void *handle) { (void)handle; }

NvS32 NV_API_CALL os_imex_channel_count(void) { return 0; }

NvS32 NV_API_CALL os_imex_channel_get(NvU64 descriptor) {
    (void)descriptor;
    return -1;
}

NV_STATUS NV_API_CALL nv_acquire_fabric_mgmt_cap(int fd, int *duplicate) {
    (void)fd, (void)duplicate;
    return NV_ERR_NOT_SUPPORTED;
}

/* --- Tegra -----------------------------------------------------------------
 */

void NV_API_CALL nv_disable_clk(nv_state_t *nv, TEGRASOC_WHICH_CLK clock) {
    (void)nv, (void)clock;
}

NV_STATUS NV_API_CALL nv_enable_clk(nv_state_t *nv, TEGRASOC_WHICH_CLK clock) {
    (void)nv, (void)clock;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_get_max_freq(nv_state_t *nv, TEGRASOC_WHICH_CLK clock,
                                      NvU32 *frequency) {
    (void)nv, (void)clock, (void)frequency;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_set_freq(nv_state_t *nv, TEGRASOC_WHICH_CLK clock,
                                  NvU32 frequency) {
    (void)nv, (void)clock, (void)frequency;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_get_disp_smmu_stream_ids(nv_state_t *nv, NvU32 *iso,
                                             NvU32 *niso) {
    (void)nv, (void)iso, (void)niso;
}

NV_STATUS NV_API_CALL nv_get_syncpoint_aperture(NvU32 id, NvU64 *base,
                                                NvU64 *offset, NvU32 *size) {
    (void)id, (void)base, (void)offset, (void)size;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_get_updated_emu_seg(NvU32 *start, NvU32 *end) {
    (void)start, (void)end;
}

NV_STATUS NV_API_CALL nv_imp_get_import_data(TEGRA_IMP_IMPORT_DATA *data) {
    (void)data;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_imp_get_uefi_data(nv_state_t *nv, NvU32 *iso,
                                           NvU32 *floor) {
    (void)nv, (void)iso, (void)floor;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_imp_icc_set_bw(nv_state_t *nv, NvU32 average,
                                        NvU32 floor) {
    (void)nv, (void)average, (void)floor;
    return NV_ERR_NOT_SUPPORTED;
}

void NV_API_CALL nv_pci_tegra_pm_deinit(nv_state_t *nv) { (void)nv; }

NvBool NV_API_CALL nv_pci_tegra_pm_init(nv_state_t *nv) {
    (void)nv;
    return NV_FALSE;
}

NV_STATUS NV_API_CALL nv_tegra_dce_client_ipc_send_recv(NvU32 client,
                                                        void *message,
                                                        NvU32 length) {
    (void)client, (void)message, (void)length;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_tegra_dce_register_ipc_client(
    NvU32 type, void *data, nvTegraDceClientIpcCallback callback,
    NvU32 *handle) {
    (void)type, (void)data, (void)callback, (void)handle;
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL nv_tegra_dce_unregister_ipc_client(NvU32 handle) {
    (void)handle;
    return NV_ERR_NOT_SUPPORTED;
}

NvU32 NV_API_CALL nv_tegra_get_rm_interface_type(NvU32 type) {
    (void)type;
    return 0;
}

NV_STATUS NV_API_CALL os_tegra_igpu_perf_boost(void *handle, NvBool enable,
                                               NvU32 duration, int frequency) {
    (void)handle, (void)enable, (void)duration, (void)frequency;
    return NV_ERR_NOT_SUPPORTED;
}

/* --- Capabilities ----------------------------------------------------------
 */

/* MIG capabilities are files under /proc on Linux; here every client holds
 * them, so entries only need to exist. */
struct nv_cap {
    int unused;
};
static struct nv_cap caps_root;
nv_cap_t *nvidia_caps_root = &caps_root;

nv_cap_t *NV_API_CALL os_nv_cap_create_dir_entry(nv_cap_t *parent,
                                                 const char *name, int mode) {
    (void)parent, (void)name, (void)mode;
    return ucalloc(1, sizeof(struct nv_cap));
}

nv_cap_t *NV_API_CALL os_nv_cap_create_file_entry(nv_cap_t *parent,
                                                  const char *name, int mode) {
    (void)parent, (void)name, (void)mode;
    return ucalloc(1, sizeof(struct nv_cap));
}

void NV_API_CALL os_nv_cap_destroy_entry(nv_cap_t *cap) {
    if (cap != nvidia_caps_root)
        ufree(cap);
}

int NV_API_CALL os_nv_cap_validate_and_dup_fd(const nv_cap_t *cap, int fd) {
    (void)cap, (void)fd;
    return -1;
}

void NV_API_CALL os_nv_cap_close_fd(int fd) { (void)fd; }

/* --- Diagnostics -----------------------------------------------------------
 */

void NV_API_CALL os_add_record_for_crashLog(void *data, NvU32 size) {
    (void)data, (void)size;
}

void NV_API_CALL os_delete_record_for_crashLog(void *data) { (void)data; }

void NV_API_CALL os_dump_stack(void) {}

void NV_API_CALL os_dbg_breakpoint(void) {}

void NV_API_CALL os_bug_check(NvU32 code, const char *message) {
    (void)nv_printf(NV_DBG_ERRORS, "NVRM: bug check 0x%x: %s\n", code,
                    message != NULL ? message : "");
    static const char text[] = "nvidia-open: RM bug check";
    aether_log_panic(text, sizeof(text) - 1U);
}

/* --- NVSwitch --------------------------------------------------------------
 */

/* No NVSwitch is ever probed; these back the shared library code. */

NvlStatus nvswitch_os_acquire_fabric_mgmt_cap(void *private, NvU64 descriptor) {
    (void)private, (void)descriptor;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_add_client_event(void *handle, void *private,
                                       NvU32 event) {
    (void)handle, (void)private, (void)event;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_remove_client_event(void *handle, void *private) {
    (void)handle, (void)private;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_notify_client_event(void *handle, void *private,
                                          NvU32 event) {
    (void)handle, (void)private, (void)event;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_alloc_contig_memory(void *handle, void **address,
                                          NvU32 size, NvBool dma32) {
    (void)handle, (void)address, (void)size, (void)dma32;
    return NVL_ERR_NOT_SUPPORTED;
}

void nvswitch_os_free_contig_memory(void *handle, void *address, NvU32 size) {
    (void)handle, (void)address, (void)size;
}

NvlStatus nvswitch_os_map_dma_region(void *handle, void *address, NvU64 *dma,
                                     NvU32 size, NvU32 direction) {
    (void)handle, (void)address, (void)dma, (void)size, (void)direction;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_unmap_dma_region(void *handle, void *address, NvU64 dma,
                                       NvU32 size, NvU32 direction) {
    (void)handle, (void)address, (void)dma, (void)size, (void)direction;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_sync_dma_region_for_cpu(void *handle, NvU64 dma,
                                              NvU32 size, NvU32 direction) {
    (void)handle, (void)dma, (void)size, (void)direction;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_sync_dma_region_for_device(void *handle, NvU64 dma,
                                                 NvU32 size, NvU32 direction) {
    (void)handle, (void)dma, (void)size, (void)direction;
    return NVL_ERR_NOT_SUPPORTED;
}

NvlStatus nvswitch_os_set_dma_mask(void *handle, NvU32 width) {
    (void)handle, (void)width;
    return NVL_ERR_NOT_SUPPORTED;
}

void *nvswitch_os_malloc_trace(NvLength size, const char *file, NvU32 line) {
    (void)file, (void)line;
    return umalloc((size_t)size);
}

void nvswitch_os_free(void *memory) { ufree(memory); }

void *nvswitch_os_memcpy(void *destination, const void *source, NvLength size) {
    return memcpy(destination, source, (size_t)size);
}

void *nvswitch_os_memset(void *destination, int value, NvLength size) {
    return memset(destination, value, (size_t)size);
}

NvLength nvswitch_os_strlen(const char *text) { return strlen(text); }

int nvswitch_os_strncmp(const char *left, const char *right, NvLength length) {
    for (NvLength index = 0; index < length; ++index) {
        unsigned char a = (unsigned char)left[index];
        unsigned char b = (unsigned char)right[index];
        if (a != b || a == 0)
            return a - b;
    }
    return 0;
}

NvU32 nvswitch_os_mem_read32(const volatile void *address) {
    return *(const volatile NvU32 *)address;
}

void nvswitch_os_mem_write32(volatile void *address, NvU32 data) {
    *(volatile NvU32 *)address = data;
}

int nvswitch_os_vsnprintf(char *buffer, NvLength size, const char *format,
                          va_list arguments) {
    return os_vsnprintf(buffer, (NvU32)size, format, arguments);
}

int nvswitch_os_snprintf(char *buffer, NvLength size, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = os_vsnprintf(buffer, (NvU32)size, format, arguments);
    va_end(arguments);
    return result;
}

void nvswitch_os_print(int level, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    (void)nv_vprintf((NvU32)level, format, arguments);
    va_end(arguments);
}

void nvswitch_os_assert_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    (void)nv_vprintf(NV_DBG_ERRORS, format, arguments);
    va_end(arguments);
}

void nvswitch_os_report_error(void *handle, NvU32 code, const char *format,
                              ...) {
    (void)handle, (void)code;
    va_list arguments;
    va_start(arguments, format);
    (void)nv_vprintf(NV_DBG_ERRORS, format, arguments);
    va_end(arguments);
}

void nvswitch_os_sleep(unsigned int milliseconds) {
    (void)os_delay(milliseconds);
}

NvU64 nvswitch_os_get_platform_time(void) { return os_get_monotonic_time_ns(); }

NvU64 nvswitch_os_get_platform_time_epoch(void) {
    NvU32 seconds = 0, microseconds = 0;
    (void)os_get_system_time(&seconds, &microseconds);
    return (NvU64)seconds * 1000000000ULL + (NvU64)microseconds * 1000ULL;
}

NvlStatus nvswitch_os_get_os_version(NvU32 *major, NvU32 *minor, NvU32 *build) {
    if (major != NULL)
        *major = 0;
    if (minor != NULL)
        *minor = 0;
    if (build != NULL)
        *build = 0;
    return NVL_SUCCESS;
}

NvlStatus nvswitch_os_get_pid(NvU32 *pid) {
    if (pid != NULL)
        *pid = os_get_current_process();
    return NVL_SUCCESS;
}

NvlStatus nvswitch_os_get_supported_register_events_params(NvBool *many,
                                                           NvBool *data) {
    if (many != NULL)
        *many = NV_FALSE;
    if (data != NULL)
        *data = NV_FALSE;
    return NVL_SUCCESS;
}

int nvswitch_os_is_admin(void) { return 1; }

int nvswitch_os_is_fabric_manager(void *private) {
    (void)private;
    return 0;
}

NvBool nvswitch_os_is_uuid_in_blacklist(NvUuid *uuid) {
    (void)uuid;
    return NV_FALSE;
}

void nvswitch_os_override_platform(void *handle, NvBool *rtlsim) {
    (void)handle;
    if (rtlsim != NULL)
        *rtlsim = NV_FALSE;
}

NvlStatus nvswitch_os_read_registry_dword(void *handle, const char *name,
                                          NvU32 *data) {
    (void)handle, (void)name, (void)data;
    return NVL_ERR_NOT_SUPPORTED;
}
