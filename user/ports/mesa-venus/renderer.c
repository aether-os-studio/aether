/* Native transport for the Mesa Venus renderer. Command rings and memory
 * objects live in device windows granted by the Aether display service. */
#include "vn_renderer_internal.h"
#include "vn_instance.h"
#include "virtio/virtio-gpu/venus_hw.h"
#include "drm-uapi/virtgpu_drm.h"
#include <aether/boot.h>
#include <aether/monitor.h>
#include <aether/ring.h>
#include <aether/syscall.h>
#include <drmdrv.h>
#include <stdatomic.h>

struct gpu {
    struct vn_renderer base;
    struct drmdrv device;
    struct drmdrv_buffer commands;
    struct vn_renderer_shmem_cache cache;
    struct ulock lock;
    _Atomic uint32_t changed;
};

struct shmem {
    struct vn_renderer_shmem base;
    struct drmdrv_allocation allocation;
};

struct buffer {
    struct vn_renderer_bo base;
    struct drmdrv_allocation allocation;
};

struct timeline {
    struct vn_renderer_sync base;
    _Atomic uint64_t value;
};

static int open_renderer(void *opaque, const char *name, aether_handle_t ep) {
    struct gpu *gpu = opaque;
    const char *device = getenv("AETHER_DISPLAY");
    if (device && *device && strcmp(name, device))
        return 0;
    struct drmdrv *drm = &gpu->device;
    if (drmdrv_open_for(drm, ep, 1, 0, AETHER_DISPLAY_RENDER))
        return 0;
    struct aether_display_identity identity;
    struct drmdrv_renderer renderer;
    struct virgl_renderer_capset_venus cap = {0};
    uint32_t id = VIRTGPU_DRM_CAPSET_VENUS;
    if (drmdrv_identity(drm, &identity) ||
        strcmp(identity.name, "virtio_gpu") ||
        drmdrv_capset(drm, id, &renderer, &cap, sizeof(cap), NULL) ||
        renderer.id != id || !cap.supports_blob_id_0 ||
        !cap.allow_vk_wait_syncs || !cap.supports_multiple_timelines ||
        cap.use_guest_vram || drmdrv_select_renderer(drm, id)) {
        drmdrv_close(drm);
        return 0;
    }

    struct vn_renderer_info *info = &gpu->base.info;
    info->pci.vendor_id = identity.vendor;
    info->pci.device_id = identity.device;
    info->pci.has_bus_info = identity.pci;
    info->pci.props = (VkPhysicalDevicePCIBusInfoPropertiesEXT){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT,
        .pciDomain = identity.segment,
        .pciBus = identity.bus,
        .pciDevice = identity.slot,
        .pciFunction = identity.function};
    info->wire_format_version = cap.wire_format_version;
    info->vk_xml_version = cap.vk_xml_version;
    info->vk_ext_command_serialization_spec_version =
        cap.vk_ext_command_serialization_spec_version;
    info->vk_mesa_venus_protocol_spec_version =
        cap.vk_mesa_venus_protocol_spec_version;
    memcpy(info->vk_extension_mask, cap.vk_extension_mask1,
           sizeof(cap.vk_extension_mask1));
    info->has_timeline_sync = true;
    info->max_timeline_count =
        sizeof(((struct vn_instance *)0)->ring_idx_used_mask) * CHAR_BIT;
    return 1;
}

static void destroy_shmem(struct vn_renderer *renderer,
                          struct vn_renderer_shmem *base) {
    struct gpu *gpu = (struct gpu *)renderer;
    struct shmem *mem = (struct shmem *)base;
    ulock_lock(&gpu->lock);
    drmdrv_release(&gpu->device, &mem->allocation);
    ulock_unlock(&gpu->lock);
    free(mem);
}

static void recycle_shmem(struct vn_renderer *renderer,
                          struct vn_renderer_shmem *base) {
    struct gpu *gpu = (struct gpu *)renderer;
    if (!vn_renderer_shmem_cache_add(&gpu->cache, base))
        destroy_shmem(renderer, base);
}

static struct vn_renderer_shmem *create_shmem(struct vn_renderer *renderer,
                                              size_t size) {
    struct gpu *gpu = (struct gpu *)renderer;
    struct vn_renderer_shmem *cached =
        vn_renderer_shmem_cache_get(&gpu->cache, size);
    if (cached) {
        cached->refcount = VN_REFCOUNT_INIT(1);
        return cached;
    }
    struct shmem *mem = calloc(1, sizeof(*mem));
    if (!mem)
        return NULL;
    struct aether_display_allocation desc = {.size = size,
                                             .flags = AETHER_DISPLAY_MAPPABLE};
    ulock_lock(&gpu->lock);
    int status = drmdrv_allocate(&gpu->device, &desc, &mem->allocation);
    ulock_unlock(&gpu->lock);
    if (status) {
        free(mem);
        return NULL;
    }
    mem->base = (struct vn_renderer_shmem){.refcount = VN_REFCOUNT_INIT(1),
                                           .res_id = mem->allocation.resource,
                                           .mmap_size = mem->allocation.size,
                                           .mmap_ptr = mem->allocation.mapping};
    return &mem->base;
}

static VkResult sync_create(struct vn_renderer *renderer, uint64_t value,
                            struct vn_renderer_sync **out) {
    struct timeline *sync = calloc(1, sizeof(*sync));
    if (!sync)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    atomic_init(&sync->value, value);
    *out = &sync->base;
    return VK_SUCCESS;
}

static void sync_destroy(struct vn_renderer *renderer,
                         struct vn_renderer_sync *sync) {
    free(sync);
}

static VkResult sync_read(struct vn_renderer *renderer,
                          struct vn_renderer_sync *sync, uint64_t *value) {
    *value = atomic_load(&((struct timeline *)sync)->value);
    return VK_SUCCESS;
}

static VkResult sync_reset(struct vn_renderer *renderer,
                           struct vn_renderer_sync *sync) {
    atomic_store(&((struct timeline *)sync)->value, 0);
    return VK_SUCCESS;
}

static VkResult sync_write(struct vn_renderer *renderer,
                           struct vn_renderer_sync *sync, uint64_t value) {
    struct timeline *point = (struct timeline *)sync;
    uint64_t prev = atomic_load(&point->value);
    while (value > prev) {
        if (atomic_compare_exchange_weak(&point->value, &prev, value)) {
            aether_ring_notify(&((struct gpu *)renderer)->changed);
            break;
        }
    }
    return VK_SUCCESS;
}

static VkResult wait_syncs(struct vn_renderer *renderer,
                           const struct vn_renderer_wait *wait) {
    struct gpu *gpu = (struct gpu *)renderer;
    uint64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t deadline =
        wait->timeout < UINT64_MAX - now ? now + wait->timeout : UINT64_MAX;
    for (;;) {
        uint32_t before = aether_ring_arm(&gpu->changed);
        uint32_t done = 0;
        for (uint32_t i = 0; i < wait->sync_count; ++i) {
            uint64_t value;
            sync_read(renderer, wait->syncs[i], &value);
            if (value >= wait->sync_values[i])
                ++done;
        }
        if (done == wait->sync_count || (done && wait->wait_any))
            return VK_SUCCESS;
        if (!wait->timeout)
            return VK_TIMEOUT;
        int status =
            aether_futex_wait((uint32_t *)&gpu->changed, before, deadline);
        if (status == AETHER_TIMED_OUT)
            return VK_TIMEOUT;
        if (status && status != AETHER_BUSY)
            return VK_ERROR_DEVICE_LOST;
    }
}

static VkResult submit(struct vn_renderer *renderer,
                       const struct vn_renderer_submit_batch *batch) {
    struct gpu *gpu = (struct gpu *)renderer;
    struct drmdrv_buffer *cmd = &gpu->commands;
    if (batch->cs_size > gpu->device.max_stream_bytes)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    ulock_lock(&gpu->lock);
    int status = 0;
    if (!cmd->handle || cmd->size < batch->cs_size) {
        if (cmd->handle)
            drmdrv_buffer_destroy(&gpu->device, cmd->handle);
        *cmd = (struct drmdrv_buffer){0};
        status = drmdrv_buffer_create_sized(&gpu->device, 1, 1,
                                            AETHER_DISPLAY_FORMAT_XRGB8888,
                                            batch->cs_size, cmd, NULL);
    }
    if (!status) {
        if (batch->cs_size)
            memcpy((void *)cmd->address, batch->cs_data, batch->cs_size);
        struct aether_display_submit stream = {
            .buffer = cmd->identifier,
            .length = batch->cs_size,
            .flags = batch->sync_count ? AETHER_DISPLAY_SUBMIT_FENCE : 0,
            .timeline = batch->ring_idx};
        status = drmdrv_submit(&gpu->device, &stream);
    }
    ulock_unlock(&gpu->lock);
    if (status)
        return VK_ERROR_DEVICE_LOST;
    for (uint32_t i = 0; i < batch->sync_count; ++i)
        sync_write(renderer, batch->syncs[i], batch->sync_values[i]);
    return VK_SUCCESS;
}

static VkResult create_bo(struct vn_renderer *renderer,
                          struct vn_renderer_submit_batch *batch,
                          VkDeviceSize size, vn_object_id token,
                          VkMemoryPropertyFlags flags,
                          VkExternalMemoryHandleTypeFlags external_handles,
                          struct vn_renderer_bo **out) {
    struct gpu *gpu = (struct gpu *)renderer;
    if (batch) {
        VkResult result = submit(renderer, batch);
        if (result != VK_SUCCESS)
            return result;
    }
    struct buffer *bo = calloc(1, sizeof(*bo));
    if (!bo)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    struct aether_display_allocation desc = {.token = token, .size = size};
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        desc.flags |= AETHER_DISPLAY_MAPPABLE;
    if (external_handles)
        desc.flags |= AETHER_DISPLAY_SHAREABLE;
    ulock_lock(&gpu->lock);
    int status = drmdrv_allocate(&gpu->device, &desc, &bo->allocation);
    ulock_unlock(&gpu->lock);
    if (status) {
        free(bo);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    bo->base = (struct vn_renderer_bo){.refcount = VN_REFCOUNT_INIT(1),
                                       .res_id = bo->allocation.resource,
                                       .mmap_size = bo->allocation.size,
                                       .mmap_ptr = bo->allocation.mapping};
    *out = &bo->base;
    return VK_SUCCESS;
}

static bool destroy_bo(struct vn_renderer *renderer,
                       struct vn_renderer_bo *base) {
    struct gpu *gpu = (struct gpu *)renderer;
    struct buffer *bo = (struct buffer *)base;
    ulock_lock(&gpu->lock);
    drmdrv_release(&gpu->device, &bo->allocation);
    ulock_unlock(&gpu->lock);
    free(bo);
    return true;
}

static void *map_bo(struct vn_renderer *renderer, struct vn_renderer_bo *bo,
                    void *placed_addr) {
    return placed_addr && placed_addr != bo->mmap_ptr ? NULL : bo->mmap_ptr;
}

static void order_memory(struct vn_renderer *renderer,
                         struct vn_renderer_bo *bo, VkDeviceSize offset,
                         VkDeviceSize size) {
    atomic_thread_fence(memory_order_seq_cst);
}

static void destroy(struct vn_renderer *renderer,
                    const VkAllocationCallbacks *alloc) {
    struct gpu *gpu = (struct gpu *)renderer;
    vn_renderer_shmem_cache_fini(&gpu->cache);
    drmdrv_close(&gpu->device);
    vk_free(alloc, gpu);
}

VkResult vn_renderer_create_aether(struct vn_instance *instance,
                                   const VkAllocationCallbacks *alloc,
                                   struct vn_renderer **out) {
    struct gpu *gpu = vk_zalloc(alloc, sizeof(*gpu), VN_DEFAULT_ALIGN,
                                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
    if (!gpu)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    ulock_init(&gpu->lock);
    if (ambus_visit(aether_entry_bootstrap()->endpoint, "display/",
                    open_renderer, gpu) != 1) {
        vk_free(alloc, gpu);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    gpu->base.ops = (struct vn_renderer_ops){
        .destroy = destroy, .submit = submit, .wait = wait_syncs};
    gpu->base.shmem_ops = (struct vn_renderer_shmem_ops){
        .create = create_shmem, .destroy = recycle_shmem};
    gpu->base.bo_ops = (struct vn_renderer_bo_ops){
        .create_from_device_memory = create_bo,
        .destroy = destroy_bo,
        .export_sync_file = vn_renderer_bo_export_sync_file_internal,
        .map = map_bo,
        .flush = order_memory,
        .invalidate = order_memory};
    gpu->base.sync_ops = (struct vn_renderer_sync_ops){.create = sync_create,
                                                       .destroy = sync_destroy,
                                                       .read = sync_read,
                                                       .write = sync_write,
                                                       .reset = sync_reset};
    vn_renderer_shmem_cache_init(&gpu->cache, &gpu->base, destroy_shmem);
    *out = &gpu->base;
    return VK_SUCCESS;
}
