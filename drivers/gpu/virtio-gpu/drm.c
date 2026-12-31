#include "drm.h"
#include <aether/string.h>

/* A renderer's resource of a buffer, which is the second name a buffer has and
 * the one a draw is asked in terms of. */
static int resource_create(struct drmdrv *drm,
                           struct drm_virtgpu_resource_create *create) {
    /* A resource with no extent on the screen is not a resource any later
     * request could describe, so those two are refused. */
    if (create->width == 0 || create->height == 0)
        return AETHER_INVALID;
    uint32_t depth = create->depth != 0 ? create->depth : 1;
    uint32_t array_size = create->array_size != 0 ? create->array_size : 1;
    uint32_t handle = create->bo_handle;
    struct drmdrv_buffer made;
    const struct drmdrv_buffer *buffer = NULL;
    if (handle == 0) {
        uint32_t format = 0;
        uint64_t minimum_size = create->size;
        switch (create->format) {
        case VIRTIO_GPU_FORMAT_R32G32B32A32_FLOAT:
        case VIRTIO_GPU_FORMAT_R32G32B32A32_UINT: {
            /* WebRender's GPU caches hold four 32-bit components per texel.
             * The display buffer supplies storage; the original virgl format
             * below describes its contents to the host renderer. */
            uint64_t bytes = create->width;
            if (__builtin_mul_overflow(bytes, (uint64_t)create->height,
                                       &bytes) ||
                __builtin_mul_overflow(bytes, (uint64_t)depth, &bytes) ||
                __builtin_mul_overflow(bytes, (uint64_t)array_size, &bytes) ||
                __builtin_mul_overflow(bytes, UINT64_C(16), &bytes))
                return AETHER_INVALID;
            if (bytes > minimum_size)
                minimum_size = bytes;
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        }
        case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
            /* The one a screen's own buffer is made of: three channels and no
             * alpha, which is what the display service makes when it is asked
             * for `XRGB8888`. */
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ARGB8888;
            break;
        case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ARGB8888;
            break;
        /* The two whose red channel is at the low end, and the byte buffer. */
        case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ABGR8888;
            break;
        case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XBGR8888;
            break;
        case VIRTIO_GPU_FORMAT_R8_UNORM:
        case VIRTIO_GPU_FORMAT_R8_UINT:
        case VIRTIO_GPU_FORMAT_A8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        /* The ten-bit formats, and the last two eight-bit ones, which are the
         * same four bytes arranged differently. */
        case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_R10G10B10A2_UNORM:
            format = AETHER_DISPLAY_FORMAT_ABGR8888;
            break;
        case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
            format = AETHER_DISPLAY_FORMAT_ABGR8888;
            break;
        case VIRTIO_GPU_FORMAT_B10G10R10A2_UNORM:
            format = AETHER_DISPLAY_FORMAT_ARGB8888;
            break;
        case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
        case VIRTIO_GPU_FORMAT_R8G8B8X8_SRGB:
            format = AETHER_DISPLAY_FORMAT_XBGR8888;
            break;
        case VIRTIO_GPU_FORMAT_B10G10R10X2_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_R10G10B10X2_UNORM:
            format = AETHER_DISPLAY_FORMAT_XBGR8888;
            break;
        /* The two-byte pictures, and the depth and stencil arrangements. */
        case VIRTIO_GPU_FORMAT_B5G6R5_UNORM:
        case VIRTIO_GPU_FORMAT_B5G5R5A1_UNORM:
        case VIRTIO_GPU_FORMAT_B4G4R4A4_UNORM:
        case VIRTIO_GPU_FORMAT_B5G5R5X1_UNORM:
        case VIRTIO_GPU_FORMAT_B4G4R4X4_UNORM:
        case VIRTIO_GPU_FORMAT_R16_UNORM:
        case VIRTIO_GPU_FORMAT_Z16_UNORM:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_S8_UINT:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        case VIRTIO_GPU_FORMAT_Z32_FLOAT:
        case VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT:
        case VIRTIO_GPU_FORMAT_S8_UINT_Z24_UNORM:
        case VIRTIO_GPU_FORMAT_Z24X8_UNORM:
        case VIRTIO_GPU_FORMAT_Z16_UNORM_S8_UINT:
        case VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT_AS_R8G8B8A8:
            format = AETHER_DISPLAY_FORMAT_XRGB8888;
            break;
        default:
            /* A format the screen cannot read has no buffer to be made of, so
             * this is refused before any memory is asked for: a refusal that
             * arrived afterwards would leave the caller holding a buffer it has
             * no use for and no way to know it should give back. */
            return AETHER_NOT_SUPPORTED;
        }
        int result =
            drmdrv_buffer_create_sized(drm, create->width, create->height,
                                       format, minimum_size, &made, NULL);
        if (result != AETHER_OK)
            return result;
        handle = made.handle;
        buffer = &made;
    } else {
        /* A handle that names no buffer is refused here rather than sent on:
         * the server would answer the same way, and the round trip would be
         * spent learning something this side already knows. */
        buffer = drmdrv_buffer_lookup(drm, handle);
        if (buffer == NULL)
            return AETHER_NOT_FOUND;
    }
    /* What travels is the server's name for the memory and not this library's
     * handle for it: the two number the same allocation in different
     * vocabularies, and the request is read on the other side. */
    struct aether_display_resource settings = {.buffer = buffer->identifier,
                                               .target = create->target,
                                               .format = create->format,
                                               .bind = create->bind,
                                               .width = create->width,
                                               .height = create->height,
                                               .depth = depth,
                                               .array_size = array_size,
                                               .last_level = create->last_level,
                                               .nr_samples = create->nr_samples,
                                               .flags = create->flags};
    uint32_t resource = 0;
    int result = drmdrv_resource(drm, &settings, &resource);
    if (result != AETHER_OK) {
        if (create->bo_handle == 0)
            (void)drmdrv_buffer_destroy(drm, handle);
        return result;
    }
    /* Both names go back, and the handle even when the caller supplied it: the
     * kernel writes what it used, and a caller that passed zero has no other
     * way to learn what it got. */
    create->bo_handle = handle;
    create->res_handle = resource;
    /* `size` and `stride` are left as the caller had them, which is what the
     * kernel does too -- they are marked as being there for the host to
     * validate a transfer against and nothing fills them in on this path. */
    return AETHER_OK;
}

/* What a buffer handle or a resource handle refers to. */
/* One direction of a transfer, with the two uapi structures flattened into the
 * one request the display protocol has. */
static int transfer_box(struct drmdrv *drm, uint32_t handle, uint32_t direction,
                        const struct drm_virtgpu_3d_box *box, uint32_t level,
                        uint32_t offset, uint32_t stride,
                        uint32_t layer_stride) {
    const struct drmdrv_buffer *buffer = drmdrv_buffer_lookup(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    const struct aether_display_transfer settings = {
        .buffer = buffer->identifier,
        .direction = direction,
        .x = box->x,
        .y = box->y,
        .z = box->z,
        .w = box->w,
        .h = box->h,
        .d = box->d,
        .level = level,
        .offset = offset,
        .stride = stride,
        .layer_stride = layer_stride};
    return drmdrv_transfer(drm, &settings);
}

static int resource_info(struct drmdrv *drm,
                         struct drm_virtgpu_resource_info *info) {
    struct drmdrv_buffer *buffer = NULL;
    if (info->res_handle != 0) {
        buffer = uhashmap_get(&drm->resources, info->res_handle);
    } else if (info->bo_handle != 0) {
        buffer = drmdrv_buffer_lookup(drm, info->bo_handle);
    }
    if (buffer == NULL || buffer->resource == 0)
        return AETHER_NOT_FOUND;
    info->bo_handle = buffer->handle;
    info->res_handle = buffer->resource;
    info->size = (uint32_t)buffer->size;
    info->blob_mem = 0;
    return AETHER_OK;
}

/* A command stream handed to the renderer, with the buffer table resolved to
 * the one place a stream can live. */
static int exec_buffer(struct drmdrv *drm,
                       struct drm_virtgpu_execbuffer *command) {
    if (command->command == 0 || command->size == 0)
        return AETHER_INVALID;
    if (command->num_in_syncobjs != 0 || command->num_out_syncobjs != 0)
        return AETHER_NOT_SUPPORTED;
    const uint32_t asked = VIRTGPU_EXECBUF_FENCE_FD_IN |
                           VIRTGPU_EXECBUF_FENCE_FD_OUT |
                           VIRTGPU_EXECBUF_RING_IDX;
    if ((command->flags & asked) != 0)
        return AETHER_NOT_SUPPORTED;
    return drmdrv_execbuffer(drm, (const void *)(uintptr_t)command->command,
                             command->size);
}

int virtgpu_drm_ioctl(struct drmdrv *drm, unsigned long request,
                      void *argument) {
    switch (request) {
    case DRM_IOCTL_VIRTGPU_GETPARAM: {
        struct drm_virtgpu_getparam *param =
            (struct drm_virtgpu_getparam *)argument;
        /* The caller's number is this protocol's number. */
        uint64_t answer = 0;
        int result = drmdrv_parameter(drm, (uint32_t)param->param, &answer);
        if (result != AETHER_OK)
            return result;
        /* Four bytes and not eight. */
        return drmdrv_copy_element(drm, param->value, 0, &answer, sizeof(int));
    }
    case DRM_IOCTL_VIRTGPU_CONTEXT_INIT: {
        /* The caller's structure is not read. */
        uint64_t answer = 0;
        int result =
            drmdrv_parameter(drm, AETHER_DISPLAY_PARAM_CONTEXT_INIT, &answer);
        if (result != AETHER_OK)
            return result;
        /* Zero is the machine saying it has no context to give, and it is
         * passed on as a refusal rather than as a success with a zero in it. */
        return answer != 0 ? AETHER_OK : AETHER_NOT_SUPPORTED;
    }
    case DRM_IOCTL_VIRTGPU_GET_CAPS: {
        struct drm_virtgpu_get_caps *caps =
            (struct drm_virtgpu_get_caps *)argument;
        /* The kernel refuses a size of zero before it looks at anything else,
         * and the refusal is worth keeping: a caller that asked for no room has
         * not said how much of the description it wants, and answering it with
         * a success would be a caller that goes on to read a buffer it never
         * sized. */
        if (caps->size == 0)
            return AETHER_INVALID;
        struct drmdrv_renderer renderer;
        size_t written = 0;
        int result =
            drmdrv_capset(drm, caps->cap_set_id, &renderer,
                          (void *)(uintptr_t)caps->addr, caps->size, &written);
        if (result != AETHER_OK)
            return result;
        /* The description that arrived is the device's newest, and a caller
         * that named a version newer than the device has named one that does
         * not exist. */
        if (caps->cap_set_ver > renderer.version)
            return AETHER_INVALID;
        return AETHER_OK;
    }
    case DRM_IOCTL_VIRTGPU_RESOURCE_CREATE:
        return resource_create(drm,
                               (struct drm_virtgpu_resource_create *)argument);
    case DRM_IOCTL_VIRTGPU_RESOURCE_INFO:
        return resource_info(drm, (struct drm_virtgpu_resource_info *)argument);
    case DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST: {
        struct drm_virtgpu_3d_transfer_to_host *up =
            (struct drm_virtgpu_3d_transfer_to_host *)argument;
        return transfer_box(drm, up->bo_handle, AETHER_DISPLAY_TO_HOST,
                            &up->box, up->level, up->offset, up->stride,
                            up->layer_stride);
    }
    case DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST: {
        struct drm_virtgpu_3d_transfer_from_host *down =
            (struct drm_virtgpu_3d_transfer_from_host *)argument;
        return transfer_box(drm, down->bo_handle, AETHER_DISPLAY_FROM_HOST,
                            &down->box, down->level, down->offset, down->stride,
                            down->layer_stride);
    }
    case DRM_IOCTL_VIRTGPU_MAP: {
        struct drm_virtgpu_map *map = (struct drm_virtgpu_map *)argument;
        uint64_t offset = 0;
        int result = drmdrv_map(drm, map->handle, &offset);
        if (result != AETHER_OK)
            return result;
        map->offset = offset;
        return AETHER_OK;
    }
    case DRM_IOCTL_VIRTGPU_EXECBUFFER:
        return exec_buffer(drm, (struct drm_virtgpu_execbuffer *)argument);
    case DRM_IOCTL_VIRTGPU_WAIT: {
        struct drm_virtgpu_3d_wait *wait =
            (struct drm_virtgpu_3d_wait *)argument;
        /* The handle is looked up so that one that names nothing is refused,
         * which is the kernel's answer too -- a caller waiting on a resource it
         * does not have has made a mistake worth being told about. */
        if (drmdrv_buffer_lookup(drm, wait->handle) == NULL)
            return AETHER_NOT_FOUND;
        return AETHER_OK;
    }
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
