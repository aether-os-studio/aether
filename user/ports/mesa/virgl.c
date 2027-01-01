/* Aether winsys for Mesa's Gallium VirGL driver. */
#include "pipe/p_state.h"
#include "frontend/sw_winsys.h"
#include "frontend/winsys_handle.h"
#include "virgl_winsys.h"
#include "virgl_context.h"
#include "virgl_resource.h"
#include "virgl_encode.h"
#include "virgl_public.h"
#include "gallium/winsys/virgl/common/virgl_resource_cache.h"
#include "virtio-gpu/virgl_protocol.h"
#include "drm-uapi/virtgpu_drm.h"
#include "util/format/u_format.h"
#include "util/set.h"
#include <aether/boot.h>
#include <aether/lock.h>
#include <aether/monitor.h>
#include <aether/syscall.h>
#include <drmdrv.h>
#include <port-ipc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct pipe_screen *
virgl_aether_create(struct sw_winsys *display,
                    const struct pipe_screen_config *config);

struct aether_winsys {
    struct virgl_winsys base;
    struct sw_winsys *display;
    struct drmdrv drm;
    struct ulock lock;
    struct virgl_resource_cache cache;
    struct virgl_drm_caps caps;
};

struct virgl_hw_res {
    _Atomic unsigned refs;
    struct drmdrv_buffer bo;
    struct sw_displaytarget *front;
    unsigned width, height, stride;
    enum pipe_format format;
    bool shareable, cacheable;
    struct virgl_resource_cache_entry cache_entry;
    uint64_t last_use;
};

struct command {
    struct virgl_cmd_buf base;
    struct aether_winsys *ws;
    struct drmdrv_buffer bo;
    struct set *resources;
    size_t capacity;
};

struct pipe_fence_handle {
    _Atomic unsigned refs;
    uint64_t sequence;
};

static struct aether_winsys *native(struct virgl_winsys *ws) {
    return (struct aether_winsys *)ws;
}

/* Probe the renderer on each registration. Display numbers can change across
 * boots and a display may expose modesetting without a render engine. */
static int open_device(void *opaque, const char *name, aether_handle_t ep) {
    struct aether_winsys *ws = opaque;
    const char *device = getenv("AETHER_DISPLAY");
    if (device && *device && strcmp(name, device))
        return 0;
    if (drmdrv_open_for(&ws->drm, ep, 1, 0, AETHER_DISPLAY_RENDER))
        return 0;

    struct aether_display_identity identity;
    struct drmdrv_renderer renderer;
    struct virgl_drm_caps caps = {0};
    virgl_ws_fill_new_caps_defaults(&caps);
    uint64_t mask;
    if (drmdrv_identity(&ws->drm, &identity) ||
        strcmp(identity.name, "virtio_gpu") ||
        drmdrv_parameter(&ws->drm, AETHER_DISPLAY_PARAM_SUPPORTED_CAPSET_IDS,
                         &mask)) {
        drmdrv_close(&ws->drm);
        return 0;
    }
    uint32_t id = (mask & (1u << VIRTGPU_DRM_CAPSET_VIRGL2))
                      ? VIRTGPU_DRM_CAPSET_VIRGL2
                      : VIRTGPU_DRM_CAPSET_VIRGL;
    if (drmdrv_capset(&ws->drm, id, &renderer, &caps.caps, sizeof(caps.caps),
                      NULL) ||
        renderer.id != id || renderer.bytes < sizeof(caps.caps.v1) ||
        drmdrv_select_renderer(&ws->drm, id)) {
        drmdrv_close(&ws->drm);
        return 0;
    }
    /* Display targets are native mapped buffers, not GBM allocations. */
    caps.caps.v2.capability_bits_v2 &=
        ~(VIRGL_CAP_V2_SCANOUT_USES_GBM | VIRGL_CAP_V2_QUERY_FORMAT_MODIFIER |
          VIRGL_CAP_V2_COPY_TRANSFER_BOTH_DIRECTIONS);
    ws->caps = caps;
    return 1;
}

static int get_caps(struct virgl_winsys *vws, struct virgl_drm_caps *out) {
    *out = native(vws)->caps;
    return 0;
}

static void destroy(struct virgl_winsys *vws) {
    virgl_resource_cache_flush(&native(vws)->cache);
    drmdrv_close(&native(vws)->drm);
    free(vws);
}

static void release_bo(struct aether_winsys *ws, struct drmdrv_buffer *bo) {
    if (bo->handle) {
        ulock_lock(&ws->lock);
        drmdrv_buffer_destroy(&ws->drm, bo->handle);
        ulock_unlock(&ws->lock);
    }
}

static int alloc_bo(struct aether_winsys *ws, struct drmdrv_buffer *bo,
                    size_t bytes) {
    return drmdrv_buffer_create_sized(
        &ws->drm, 1, 1, AETHER_DISPLAY_FORMAT_XRGB8888, bytes, bo, NULL);
}

static struct virgl_hw_res *
cached_resource(struct virgl_resource_cache_entry *entry) {
    return (struct virgl_hw_res *)((char *)entry -
                                   offsetof(struct virgl_hw_res, cache_entry));
}

/* The cache is protected by the winsys lock. A submitted buffer remains
 * unavailable until the service publishes its completion sequence. */
static bool busy_locked(struct aether_winsys *ws, struct virgl_hw_res *res) {
    return res->last_use > ws->drm.completed &&
           drmdrv_wait_sequence(&ws->drm, res->last_use, 0) != AETHER_OK;
}

static bool cache_busy(struct virgl_resource_cache_entry *entry, void *data) {
    return busy_locked(data, cached_resource(entry));
}

static void release_cached(struct virgl_resource_cache_entry *entry,
                           void *data) {
    struct aether_winsys *ws = data;
    struct virgl_hw_res *res = cached_resource(entry);
    drmdrv_buffer_destroy(&ws->drm, res->bo.handle);
    free(res);
}

static void drop(struct aether_winsys *ws, struct virgl_hw_res *res) {
    if (res && atomic_fetch_sub(&res->refs, 1) == 1) {
        if (res->cacheable) {
            ulock_lock(&ws->lock);
            virgl_resource_cache_add(&ws->cache, &res->cache_entry);
            ulock_unlock(&ws->lock);
            return;
        }
        if (res->front)
            ws->display->displaytarget_destroy(ws->display, res->front);
        release_bo(ws, &res->bo);
        free(res);
    }
}

static void reference(struct virgl_winsys *vws, struct virgl_hw_res **dst,
                      struct virgl_hw_res *src) {
    if (src)
        atomic_fetch_add(&src->refs, 1);
    drop(native(vws), *dst);
    *dst = src;
}

static struct virgl_hw_res *
create_resource(struct virgl_winsys *vws, enum pipe_texture_target target,
                const void *front_private, uint32_t format, uint32_t bind,
                uint32_t width, uint32_t height, uint32_t depth,
                uint32_t layers, uint32_t last_level, uint32_t samples,
                uint32_t flags, uint32_t size) {
    struct aether_winsys *ws = native(vws);
    const bool cacheable =
        target == PIPE_BUFFER &&
        !(bind & (VIRGL_BIND_SHARED | VIRGL_BIND_DISPLAY_TARGET |
                  VIRGL_BIND_SCANOUT)) &&
        !(flags & (VIRGL_RESOURCE_FLAG_MAP_PERSISTENT |
                   VIRGL_RESOURCE_FLAG_MAP_COHERENT));
    const struct virgl_resource_params params = {.size = size,
                                                 .bind = bind,
                                                 .format = format,
                                                 .flags = flags,
                                                 .nr_samples = samples,
                                                 .width = width,
                                                 .height = height,
                                                 .depth = depth,
                                                 .array_size = layers,
                                                 .last_level = last_level,
                                                 .target = target};
    if (cacheable) {
        ulock_lock(&ws->lock);
        struct virgl_resource_cache_entry *entry =
            virgl_resource_cache_remove_compatible(&ws->cache, params);
        ulock_unlock(&ws->lock);
        if (entry) {
            struct virgl_hw_res *cached = cached_resource(entry);
            atomic_store(&cached->refs, 1);
            return cached;
        }
    }
    struct virgl_hw_res *res = calloc(1, sizeof(*res));
    if (!res)
        return NULL;
    atomic_init(&res->refs, 1);
    res->format = format;
    res->width = width;
    res->height = height;
    res->stride = util_format_get_stride(format, width);
    /* Sharing is local to the guest. Keep a linear backing with the real
     * dimensions so the display service can transfer it on demand. */
    res->shareable = (bind & VIRGL_BIND_SHARED) && target == PIPE_TEXTURE_2D &&
                     depth == 1 && layers == 1 && !last_level && samples <= 1 &&
                     util_format_get_blockwidth(format) == 1 &&
                     util_format_get_blockheight(format) == 1 &&
                     util_format_get_blocksize(format) == 4;
    struct aether_display_resource desc = {.target = target,
                                           .format =
                                               pipe_to_virgl_format(format),
                                           .bind = bind & ~VIRGL_BIND_SHARED,
                                           .width = width,
                                           .height = height,
                                           .depth = depth,
                                           .array_size = layers,
                                           .last_level = last_level,
                                           .nr_samples = samples,
                                           .flags = flags};
    ulock_lock(&ws->lock);
    int status = res->shareable
                     ? drmdrv_buffer_create_sized(
                           &ws->drm, width, height,
                           AETHER_DISPLAY_FORMAT_XRGB8888, size, &res->bo, NULL)
                     : alloc_bo(ws, &res->bo, size);
    if (!status) {
        desc.buffer = res->bo.identifier;
        status = drmdrv_resource(&ws->drm, &desc, &res->bo.resource);
    }
    ulock_unlock(&ws->lock);
    if (status)
        goto fail;

    if (bind & (VIRGL_BIND_DISPLAY_TARGET | VIRGL_BIND_SCANOUT)) {
        struct winsys_handle storage = {.size = res->bo.size};
        if (!ws->display->displaytarget_create_mapped)
            goto fail;
        res->front = ws->display->displaytarget_create_mapped(
            ws->display, bind, format, width, height, res->stride,
            (void *)res->bo.address, &storage);
        if (!res->front)
            goto fail;
    }
    res->cacheable = cacheable;
    if (cacheable)
        virgl_resource_cache_entry_init(&res->cache_entry, params);
    return res;
fail:
    drop(ws, res);
    return NULL;
}

static void *resource_map(struct virgl_winsys *vws, struct virgl_hw_res *res) {
    return (void *)res->bo.address;
}

static int transfer(struct virgl_winsys *vws, struct virgl_hw_res *res,
                    const struct pipe_box *box, uint32_t stride,
                    uint32_t layer_stride, uint32_t offset, uint32_t level,
                    uint32_t direction) {
    struct aether_winsys *ws = native(vws);
    struct aether_display_transfer copy = {.buffer = res->bo.identifier,
                                           .direction = direction,
                                           .x = box->x,
                                           .y = box->y,
                                           .z = box->z,
                                           .w = box->width,
                                           .h = box->height,
                                           .d = box->depth,
                                           .level = level,
                                           .offset = offset,
                                           .stride = stride,
                                           .layer_stride = layer_stride};
    ulock_lock(&ws->lock);
    int status = drmdrv_transfer(&ws->drm, &copy);
    ulock_unlock(&ws->lock);
    return status;
}

static int put(struct virgl_winsys *vws, struct virgl_hw_res *res,
               const struct pipe_box *box, uint32_t stride,
               uint32_t layer_stride, uint32_t offset, uint32_t level) {
    return transfer(vws, res, box, stride, layer_stride, offset, level,
                    AETHER_DISPLAY_TO_HOST);
}

static int get(struct virgl_winsys *vws, struct virgl_hw_res *res,
               const struct pipe_box *box, uint32_t stride,
               uint32_t layer_stride, uint32_t offset, uint32_t level) {
    return transfer(vws, res, box, stride, layer_stride, offset, level,
                    AETHER_DISPLAY_FROM_HOST);
}

/* A transfer in the drawing stream runs after the final draw in the same
 * host GL context. The transfer writes the shared backing before the
 * virtqueue reply. Hosts without encoded transfers use a separate request. */
static void flush_frontbuffer(struct pipe_screen *screen,
                              struct pipe_context *pipe,
                              struct pipe_resource *resource, unsigned level,
                              unsigned layer, void *drawable, unsigned count,
                              struct pipe_box *boxes) {
    struct virgl_screen *vs = virgl_screen(screen);
    struct virgl_context *ctx = virgl_context(pipe);
    struct virgl_hw_res *res = virgl_resource(resource)->hw_res;
    struct sw_winsys *sw = native(vs->vws)->display;
    if (!res->front) {
        virgl_flush_eq(ctx, ctx, NULL);
        return;
    }
    struct pipe_box full = {
        .z = layer, .width = res->width, .height = res->height, .depth = 1};
    struct pipe_box *box = count == 1 && boxes ? boxes : &full;
    unsigned offset =
        box->y * res->stride + util_format_get_stride(res->format, box->x);
    bool encoded = vs->caps.caps.v2.capability_bits & VIRGL_CAP_TRANSFER;
    if (encoded) {
        if (ctx->cbuf->cdw + VIRGL_TRANSFER3D_SIZE + 1 >
            VIRGL_MAX_CMDBUF_DWORDS)
            virgl_flush_eq(ctx, ctx, NULL);
        struct virgl_transfer transfer = {.base = {.resource = resource,
                                                   .level = level,
                                                   .usage = PIPE_MAP_READ,
                                                   .box = *box,
                                                   .stride = res->stride},
                                          .offset = offset,
                                          .hw_res = res};
        virgl_encode_transfer(vs, ctx->cbuf, &transfer,
                              VIRGL_TRANSFER_FROM_HOST);
    }
    virgl_flush_eq(ctx, ctx, NULL);
    if (!encoded && get(vs->vws, res, box, res->stride, 0, offset, level))
        return;
    sw->displaytarget_display(sw, res->front, drawable, count, boxes);
}

/* The command buffer is itself a DRM mapping. Keep every referenced object
 * alive until the display service has consumed the stream. */
static struct virgl_cmd_buf *create_cmd(struct virgl_winsys *vws,
                                        uint32_t size) {
    struct aether_winsys *ws = native(vws);
    if (size > ws->drm.max_stream_bytes / sizeof(uint32_t))
        return NULL;
    struct command *cmd = calloc(1, sizeof(*cmd));
    if (!cmd)
        return NULL;
    cmd->ws = ws;
    cmd->resources = _mesa_pointer_set_create(NULL);
    if (!cmd->resources) {
        free(cmd);
        return NULL;
    }
    ulock_lock(&ws->lock);
    cmd->capacity = (size_t)size * sizeof(uint32_t);
    /* Leave one encoder-sized range available while a preceding batch is
     * in flight. Small upload streams do not need a full-size command BO. */
    int status = alloc_bo(ws, &cmd->bo, 2 * cmd->capacity);
    ulock_unlock(&ws->lock);
    if (status) {
        _mesa_set_destroy(cmd->resources, NULL);
        free(cmd);
        return NULL;
    }
    cmd->base.buf = (uint32_t *)cmd->bo.address;
    return &cmd->base;
}

static void clear_cmd(struct command *cmd) {
    set_foreach(cmd->resources, entry)
        drop(cmd->ws, (struct virgl_hw_res *)entry->key);
    _mesa_set_clear(cmd->resources, NULL);
    cmd->base.cdw = 0;
}

static void destroy_cmd(struct virgl_cmd_buf *base) {
    struct command *cmd = (struct command *)base;
    clear_cmd(cmd);
    _mesa_set_destroy(cmd->resources, NULL);
    release_bo(cmd->ws, &cmd->bo);
    free(cmd);
}

static void emit_res(struct virgl_winsys *vws, struct virgl_cmd_buf *base,
                     struct virgl_hw_res *res, bool emit) {
    struct command *cmd = (struct command *)base;
    if (emit)
        base->buf[base->cdw++] = res->bo.resource;
    bool found;
    if (_mesa_set_search_or_add(cmd->resources, res, &found) && !found)
        atomic_fetch_add(&res->refs, 1);
}

static bool referenced(struct virgl_winsys *vws, struct virgl_cmd_buf *base,
                       struct virgl_hw_res *res) {
    return _mesa_set_search(((struct command *)base)->resources, res) != NULL;
}

static int drain(struct aether_winsys *ws) {
    if (ws->drm.queued == ws->drm.completed)
        return AETHER_OK;
    const struct aether_display_submit sync = {.flags =
                                                   AETHER_DISPLAY_SUBMIT_DRAIN};
    return drmdrv_submit(&ws->drm, &sync);
}

/* A fence can also publish a shared image before the end of a frame.
 * The stream can name only one producer image per command. Submit
 * synchronously if we cannot track all of its possible outputs. */
static bool stream_output(struct command *cmd, bool fenced, uint32_t *output) {
    if (!fenced && !cmd->base.end_of_frame)
        return false;
    uint32_t image = 0;
    set_foreach(cmd->resources, entry) {
        const struct virgl_hw_res *res = entry->key;
        if (res->shareable) {
            if (image)
                return false;
            image = res->bo.identifier;
        }
    }
    *output = image;
    return image || fenced;
}

static int submit(struct virgl_winsys *vws, struct virgl_cmd_buf *base,
                  struct pipe_fence_handle **fence) {
    struct command *cmd = (struct command *)base;
    struct aether_winsys *ws = native(vws);
    struct aether_display_submit args = {
        .buffer = cmd->bo.identifier,
        .offset = (uintptr_t)base->buf - cmd->bo.address,
        .length = base->cdw * sizeof(uint32_t),
        .flags = fence ? AETHER_DISPLAY_SUBMIT_FENCE : 0};
    /* A fence may be inserted in the middle of a frame. Publish its
     * sequence now and wait only when a consumer needs the result. */
    bool queue = args.length && stream_output(cmd, fence != NULL, &args.output);
    if (queue)
        args.flags |= AETHER_DISPLAY_SUBMIT_APPEND;
    ulock_lock(&ws->lock);
    int status = AETHER_OK;
    if (queue &&
        args.offset + (size_t)args.length > cmd->bo.size - cmd->capacity) {
        status = drain(ws);
        if (!status) {
            memmove((void *)cmd->bo.address, base->buf, args.length);
            args.offset = 0;
        }
    }
    if (!status && (args.length || fence))
        status = drmdrv_submit(&ws->drm, &args);
    /* Synchronous submissions are complete before releasing the lock.
     * Their fences need no reads of mutable winsys state on other threads. */
    uint64_t sequence = ws->drm.queued > ws->drm.completed ? ws->drm.queued : 0;
    if (!status && queue && sequence) {
        set_foreach(cmd->resources, entry) {
            struct virgl_hw_res *res = (void *)entry->key;
            res->last_use = ws->drm.queued;
        }
        base->buf = (uint32_t *)(cmd->bo.address + args.offset + args.length);
    } else if (ws->drm.queued == ws->drm.completed) {
        base->buf = (uint32_t *)cmd->bo.address;
    }
    ulock_unlock(&ws->lock);
    clear_cmd(cmd);
    if (fence) {
        *fence = status ? NULL : malloc(sizeof(**fence));
        if (*fence) {
            atomic_init(&(*fence)->refs, 1);
            (*fence)->sequence = sequence;
        }
    }
    return status;
}

static void resource_wait(struct virgl_winsys *vws, struct virgl_hw_res *res) {
    struct aether_winsys *ws = native(vws);
    ulock_lock(&ws->lock);
    if (busy_locked(ws, res))
        drain(ws);
    ulock_unlock(&ws->lock);
}

static bool resource_busy(struct virgl_winsys *vws, struct virgl_hw_res *res) {
    struct aether_winsys *ws = native(vws);
    ulock_lock(&ws->lock);
    bool busy = busy_locked(ws, res);
    ulock_unlock(&ws->lock);
    return busy;
}

static bool fence_wait(struct virgl_winsys *ws, struct pipe_fence_handle *fence,
                       uint64_t timeout) {
    return fence && (!fence->sequence ||
                     drmdrv_wait_sequence(&native(ws)->drm, fence->sequence,
                                          timeout) == AETHER_OK);
}

static void fence_reference(struct virgl_winsys *ws,
                            struct pipe_fence_handle **dst,
                            struct pipe_fence_handle *src) {
    if (src)
        atomic_fetch_add(&src->refs, 1);
    if (*dst && atomic_fetch_sub(&(*dst)->refs, 1) == 1)
        free(*dst);
    *dst = src;
}

static int export_fence(struct virgl_winsys *ws,
                        struct pipe_fence_handle *fence) {
    return -1;
}

static bool export_resource(struct virgl_winsys *ws, struct virgl_hw_res *res,
                            uint32_t stride, struct winsys_handle *handle) {
    if (handle->type != WINSYS_HANDLE_TYPE_FD || !res->shareable ||
        handle->plane || stride != res->bo.pitch)
        return false;
    int64_t copy = aether_duplicate_handle(
        res->bo.memory, 0,
        AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_INSPECT |
            AETHER_RIGHT_TRANSFER | AETHER_RIGHT_DUPLICATE);
    if (copy < 0)
        return false;
    int fd = port_memory_import(copy, res->bo.size, PORT_MEMORY_IMAGE);
    if (fd < 0)
        return false;
    handle->handle = fd;
    handle->stride = stride;
    handle->size = res->bo.size;
    handle->modifier = 0;
    return true;
}

struct pipe_screen *
virgl_aether_create(struct sw_winsys *display,
                    const struct pipe_screen_config *config) {
    struct aether_winsys *ws = calloc(1, sizeof(*ws));
    if (!ws)
        return NULL;
    ulock_init(&ws->lock);
    if (ambus_visit(aether_entry_bootstrap()->endpoint, "display/", open_device,
                    ws) != 1) {
        free(ws);
        return NULL;
    }
    /* Match the expiry interval used by the other VirGL winsys backends. */
    virgl_resource_cache_init(&ws->cache, 1000000, cache_busy, release_cached,
                              ws);
    ws->display = display;
    ws->base = (struct virgl_winsys){
        .supports_encoded_transfers = 1,
        .get_caps = get_caps,
        .destroy = destroy,
        .resource_create = create_resource,
        .resource_reference = reference,
        .resource_map = resource_map,
        .resource_is_busy = resource_busy,
        .resource_wait = resource_wait,
        .resource_get_handle = export_resource,
        .transfer_put = put,
        .transfer_get = get,
        .cmd_buf_create = create_cmd,
        .cmd_buf_destroy = destroy_cmd,
        .emit_res = emit_res,
        .res_is_referenced = referenced,
        .submit_cmd = submit,
        .fence_wait = fence_wait,
        .fence_reference = fence_reference,
        .fence_get_fd = export_fence,
    };
    struct pipe_screen *screen = virgl_create_screen(&ws->base, config);
    if (!screen) {
        destroy(&ws->base);
        return NULL;
    }
    screen->flush_frontbuffer = flush_frontbuffer;
    return screen;
}
