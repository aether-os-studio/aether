#include "config.h"
#include <mesa/virgl/virgl_hw.h>
#include <mesa/virgl/virgl_protocol.h>
#include <mesa/virgl/pipe.h>
#include "aether.h"
#include "output-capture.h"
#include "shared/helpers.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* One Gallium context per display service. State objects are local to that
 * context, while resources carry identifiers allocated by the display. */
enum object {
    VS = 1,
    FS_TEXTURE,
    FS_COLOR,
    BLEND,
    DEPTH,
    RASTER,
    LAYOUT,
    NEAREST,
    LINEAR,
    TARGET,
    VIEW
};

struct aether_gpu {
    struct drmdrv *drm;
    struct wl_list textures;
    struct wl_array vertices, draws;
    uint32_t *commands;
    size_t capacity, count;
    int error;
    bool announced;
};

struct texture {
    struct wl_list link;
    struct wl_listener destroy;
    struct weston_surface *surface;
    struct aether_gpu *gpu;
    struct drmdrv_buffer bo;
    uint32_t format;
    pixman_region32_t dirty;
};

struct draw {
    struct weston_paint_node *node;
    uint32_t first, count;
};

struct vertex {
    float x, y, s, t;
};

static const char vertex_shader[] = "VERT\n"
                                    "DCL IN[0]\n"
                                    "DCL IN[1]\n"
                                    "DCL OUT[0], POSITION\n"
                                    "DCL OUT[1], GENERIC[0]\n"
                                    "MOV OUT[0], IN[0]\n"
                                    "MOV OUT[1], IN[1]\n"
                                    "END\n";

static const char texture_shader[] = "FRAG\n"
                                     "DCL IN[0], GENERIC[0], LINEAR\n"
                                     "DCL OUT[0], COLOR\n"
                                     "DCL SAMP[0]\n"
                                     "DCL SVIEW[0], 2D, FLOAT\n"
                                     "DCL CONST[0]\n"
                                     "DCL TEMP[0]\n"
                                     "TEX TEMP[0], IN[0], SAMP[0], 2D\n"
                                     "MUL OUT[0], TEMP[0], CONST[0]\n"
                                     "END\n";

static const char color_shader[] = "FRAG\n"
                                   "DCL OUT[0], COLOR\n"
                                   "DCL CONST[0]\n"
                                   "MOV OUT[0], CONST[0]\n"
                                   "END\n";

static uint32_t bits(float value) {
    uint32_t result;
    memcpy(&result, &value, sizeof(result));
    return result;
}

static int submit(struct aether_gpu *gpu) {
    if (!gpu->error && gpu->count)
        gpu->error = drmdrv_execbuffer(gpu->drm, gpu->commands,
                                       gpu->count * sizeof(uint32_t));
    gpu->count = 0;
    return gpu->error;
}

/* Never split a VirGL command. Submit complete batches as the transport
 * fills, so the scene size does not depend on the virtqueue geometry. */
static uint32_t *command(struct aether_gpu *gpu, unsigned op, unsigned object,
                         size_t size) {
    if (gpu->error)
        return NULL;
    size_t limit = gpu->drm->max_stream_bytes / sizeof(uint32_t);
    if (size > UINT16_MAX || size + 1 > limit) {
        gpu->error = AETHER_LIMIT;
        return NULL;
    }
    if (gpu->count + size + 1 > limit && submit(gpu))
        return NULL;
    size_t need = gpu->count + size + 1;
    if (need > gpu->capacity) {
        size_t capacity = need > limit / 2 ? limit : 2 * need;
        uint32_t *storage = realloc(gpu->commands, capacity * sizeof(*storage));
        if (!storage) {
            gpu->error = AETHER_NO_MEMORY;
            return NULL;
        }
        gpu->commands = storage;
        gpu->capacity = capacity;
    }
    uint32_t *p = gpu->commands + gpu->count;
    gpu->count = need;
    *p++ = VIRGL_CMD0(op, object, size);
    memset(p, 0, size * sizeof(*p));
    return p;
}

static void emit_words(struct aether_gpu *gpu, unsigned op, unsigned object,
                       const uint32_t *data, size_t count) {
    uint32_t *p = command(gpu, op, object, count);
    if (p)
        memcpy(p, data, count * sizeof(*data));
}

#define EMIT(g, op, type, ...)                                                 \
    do {                                                                       \
        const uint32_t payload[] = {__VA_ARGS__};                              \
        emit_words(g, VIRGL_CCMD_##op, VIRGL_OBJECT_##type, payload,           \
                   ARRAY_LENGTH(payload));                                     \
    } while (0)

static void shader(struct aether_gpu *gpu, unsigned id, unsigned stage,
                   const char *tgsi) {
    size_t bytes = strlen(tgsi) + 1;
    size_t header = VIRGL_OBJ_SHADER_HDR_SIZE(0);
    uint32_t *p = command(gpu, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SHADER,
                          header + (bytes + 3) / 4);
    if (!p)
        return;
    p[0] = id;
    p[1] = stage;
    p[2] = bytes;
    p[3] = bytes; /* upper bound on the token storage for this TGSI text */
    memcpy(p + header, tgsi, bytes);
}

static void sampler(struct aether_gpu *gpu, unsigned id, unsigned filter) {
    uint32_t *p =
        command(gpu, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_STATE,
                VIRGL_OBJ_SAMPLER_STATE_SIZE);
    if (!p)
        return;
    p[0] = id;
    p[1] = VIRGL_OBJ_SAMPLE_STATE_S0_WRAP_S(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
           VIRGL_OBJ_SAMPLE_STATE_S0_WRAP_T(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
           VIRGL_OBJ_SAMPLE_STATE_S0_WRAP_R(PIPE_TEX_WRAP_CLAMP_TO_EDGE) |
           VIRGL_OBJ_SAMPLE_STATE_S0_MIN_IMG_FILTER(filter) |
           VIRGL_OBJ_SAMPLE_STATE_S0_MAG_IMG_FILTER(filter) |
           VIRGL_OBJ_SAMPLE_STATE_S0_MIN_MIP_FILTER(PIPE_TEX_MIPFILTER_NONE);
}

static int resource(struct aether_gpu *gpu, struct drmdrv_buffer *bo,
                    unsigned target, unsigned format, uint32_t bind,
                    uint32_t flags) {
    struct aether_display_resource desc = {
        .buffer = bo->identifier,
        .target = target,
        .format = format,
        .bind = bind,
        .flags = flags,
        .width = target == PIPE_BUFFER ? bo->pitch : bo->width,
        .height = bo->height,
        .depth = 1,
        .array_size = 1};
    return drmdrv_resource(gpu->drm, &desc, &bo->resource);
}

static int pipeline(struct aether_gpu *gpu) {
    shader(gpu, VS, VIRGL_SHADER_VERTEX, vertex_shader);
    shader(gpu, FS_TEXTURE, VIRGL_SHADER_FRAGMENT, texture_shader);
    shader(gpu, FS_COLOR, VIRGL_SHADER_FRAGMENT, color_shader);
    EMIT(gpu, BIND_SHADER, NULL, VS, VIRGL_SHADER_VERTEX);
    uint32_t *blend = command(gpu, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_BLEND,
                              VIRGL_OBJ_BLEND_SIZE);
    if (!blend)
        return gpu->error;
    blend[0] = BLEND;
    blend[VIRGL_OBJ_BLEND_S2(0) - 1] =
        VIRGL_OBJ_BLEND_S2_RT_BLEND_ENABLE(1) |
        VIRGL_OBJ_BLEND_S2_RT_RGB_SRC_FACTOR(PIPE_BLENDFACTOR_ONE) |
        VIRGL_OBJ_BLEND_S2_RT_RGB_DST_FACTOR(PIPE_BLENDFACTOR_INV_SRC_ALPHA) |
        VIRGL_OBJ_BLEND_S2_RT_ALPHA_SRC_FACTOR(PIPE_BLENDFACTOR_ONE) |
        VIRGL_OBJ_BLEND_S2_RT_ALPHA_DST_FACTOR(PIPE_BLENDFACTOR_INV_SRC_ALPHA) |
        VIRGL_OBJ_BLEND_S2_RT_COLORMASK(15);
    EMIT(gpu, BIND_OBJECT, BLEND, BLEND);
    EMIT(gpu, CREATE_OBJECT, DSA, DEPTH, 0, 0, 0, 0);
    EMIT(gpu, BIND_OBJECT, DSA, DEPTH);
    EMIT(gpu, CREATE_OBJECT, RASTERIZER, RASTER,
         VIRGL_OBJ_RS_S0_DEPTH_CLIP(1) | VIRGL_OBJ_RS_S0_HALF_PIXEL_CENTER(1),
         bits(1), 0, 0, bits(1), 0, 0, 0);
    EMIT(gpu, BIND_OBJECT, RASTERIZER, RASTER);
    EMIT(gpu, CREATE_OBJECT, VERTEX_ELEMENTS, LAYOUT,
         offsetof(struct vertex, x), 0, 0, VIRGL_FORMAT_R32G32_FLOAT,
         offsetof(struct vertex, s), 0, 0, VIRGL_FORMAT_R32G32_FLOAT);
    EMIT(gpu, BIND_OBJECT, VERTEX_ELEMENTS, LAYOUT);
    sampler(gpu, NEAREST, PIPE_TEX_FILTER_NEAREST);
    sampler(gpu, LINEAR, PIPE_TEX_FILTER_LINEAR);
    return submit(gpu);
}

int aether_gpu_transfer(struct drmdrv *drm, const struct drmdrv_buffer *bo,
                        uint32_t direction) {
    struct aether_display_transfer box = {.buffer = bo->identifier,
                                          .direction = direction,
                                          .w = bo->width,
                                          .h = bo->height,
                                          .d = 1,
                                          .stride = bo->pitch};
    return drmdrv_transfer(drm, &box);
}

bool aether_gpu_target(struct aether_gpu *gpu, struct aether_frame *frame) {
    return !resource(
        gpu, &frame->buffer, PIPE_TEXTURE_2D, VIRGL_FORMAT_B8G8R8X8_UNORM,
        VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_SCANOUT,
        0);
}

static void free_texture(struct wl_listener *listener, void *data) {
    struct texture *texture = wl_container_of(listener, texture, destroy);
    wl_list_remove(&texture->destroy.link);
    wl_list_remove(&texture->link);
    pixman_region32_fini(&texture->dirty);
    drmdrv_buffer_destroy(texture->gpu->drm, texture->bo.handle);
    free(texture);
}

void aether_gpu_destroy(struct aether_gpu *gpu) {
    if (!gpu)
        return;
    struct texture *texture, *next;
    wl_list_for_each_safe(texture, next, &gpu->textures, link)
        free_texture(&texture->destroy, NULL);
    wl_array_release(&gpu->draws);
    wl_array_release(&gpu->vertices);
    free(gpu->commands);
    free(gpu);
}

struct aether_gpu *aether_gpu_create(struct aether_output *out) {
    struct drmdrv *drm = &out->head->drm;
    uint64_t features;
    if (!drm->max_stream_bytes ||
        drmdrv_parameter(drm, AETHER_DISPLAY_PARAM_3D_FEATURES, &features) ||
        !features)
        return NULL;
    struct aether_gpu *gpu = calloc(1, sizeof(*gpu));
    if (!gpu)
        return NULL;
    gpu->drm = drm;
    wl_array_init(&gpu->vertices);
    wl_array_init(&gpu->draws);
    wl_list_init(&gpu->textures);
    int status = pipeline(gpu);
    if (status) {
        weston_log("VirGL context initialization failed (%d)\n", status);
        aether_gpu_destroy(gpu);
        return NULL;
    }
    return gpu;
}

static struct texture *find_texture(struct aether_gpu *gpu,
                                    struct weston_surface *surface) {
    struct texture *texture;
    wl_list_for_each(texture, &gpu->textures,
                     link) if (texture->surface == surface) return texture;
    return NULL;
}

/* Weston retires surface damage once for all its paint nodes. Record it for
 * every display which has a cached copy, including temporarily occluded ones.
 */
void aether_gpu_damage(struct weston_paint_node *node) {
    struct weston_surface *surface = node->surface;
    if (!pixman_region32_not_empty(&surface->damage))
        return;
    struct weston_paint_node *peer;
    wl_list_for_each(peer, &surface->paint_node_list, surface_link) {
        if (!peer->output->backend ||
            peer->output->backend->backend_type != WESTON_BACKEND_DRM)
            continue;
        struct aether_output *out =
            container_of(peer->output, struct aether_output, base);
        if (!out->gpu)
            continue;
        struct texture *t = find_texture(out->gpu, surface);
        if (!t)
            continue;
        pixman_region32_t dirty;
        pixman_region32_init(&dirty);
        weston_surface_to_buffer_region(surface, &surface->damage, &dirty);
        pixman_region32_union(&t->dirty, &t->dirty, &dirty);
        pixman_region32_fini(&dirty);
    }
}

static struct texture *get_texture(struct aether_gpu *gpu,
                                   struct weston_surface *surface, int width,
                                   int height, unsigned format) {
    struct texture *t = find_texture(gpu, surface);
    if (t) {
        if (t->bo.width == width && t->bo.height == height &&
            t->format == format)
            return t;
        free_texture(&t->destroy, NULL);
    }
    t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->surface = surface;
    t->format = format;
    t->gpu = gpu;
    if (drmdrv_buffer_create(gpu->drm, width, height,
                             AETHER_DISPLAY_FORMAT_XRGB8888, &t->bo, NULL) ||
        resource(gpu, &t->bo, PIPE_TEXTURE_2D, format, VIRGL_BIND_SAMPLER_VIEW,
                 0)) {
        if (t->bo.handle)
            drmdrv_buffer_destroy(gpu->drm, t->bo.handle);
        free(t);
        return NULL;
    }
    pixman_region32_init_rect(&t->dirty, 0, 0, width, height);
    t->destroy.notify = free_texture;
    wl_signal_add(&surface->destroy_signal, &t->destroy);
    wl_list_insert(&gpu->textures, &t->link);
    return t;
}

static bool upload(struct texture *t, struct wl_shm_buffer *shm) {
    if (!pixman_region32_not_empty(&t->dirty))
        return true;
    struct drmdrv_buffer *bo = &t->bo;
    pixman_region32_intersect_rect(&t->dirty, &t->dirty, 0, 0, bo->width,
                                   bo->height);
    if (!pixman_region32_not_empty(&t->dirty))
        return true;
    /* Transfer the bounding box once. Rows in the two mappings may have
     * different padding, even when the visible image sizes are identical. */
    const pixman_box32_t *box = pixman_region32_extents(&t->dirty);
    size_t pitch = wl_shm_buffer_get_stride(shm);
    size_t offset = (size_t)box->y1 * bo->pitch + (size_t)box->x1 * 4;
    if (offset > UINT32_MAX)
        return false;
    wl_shm_buffer_begin_access(shm);
    const uint8_t *pixels = wl_shm_buffer_get_data(shm);
    for (int y = box->y1; y < box->y2; ++y)
        memcpy((uint8_t *)bo->address + (size_t)y * bo->pitch +
                   (size_t)box->x1 * 4,
               pixels + (size_t)y * pitch + (size_t)box->x1 * 4,
               (size_t)(box->x2 - box->x1) * 4);
    wl_shm_buffer_end_access(shm);
    struct aether_display_transfer transfer = {.buffer = bo->identifier,
                                               .direction =
                                                   AETHER_DISPLAY_TO_HOST,
                                               .x = box->x1,
                                               .y = box->y1,
                                               .w = box->x2 - box->x1,
                                               .h = box->y2 - box->y1,
                                               .d = 1,
                                               .stride = bo->pitch,
                                               .offset = offset};
    if (drmdrv_transfer(t->gpu->drm, &transfer))
        return false;
    pixman_region32_clear(&t->dirty);
    return true;
}

static bool bind_texture(struct aether_gpu *gpu,
                         struct weston_paint_node *node) {
    struct weston_buffer *buffer = node->surface->buffer_ref.buffer;
    if (!buffer || buffer->type != WESTON_BUFFER_SHM || !buffer->shm_buffer)
        return false;
    struct wl_shm_buffer *shm = buffer->shm_buffer;
    unsigned format;
    bool opaque;
    switch (wl_shm_buffer_get_format(shm)) {
    case WL_SHM_FORMAT_XRGB8888:
    case WL_SHM_FORMAT_ARGB8888:
        format = VIRGL_FORMAT_B8G8R8A8_UNORM;
        opaque = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_XRGB8888;
        break;
    case WL_SHM_FORMAT_XBGR8888:
    case WL_SHM_FORMAT_ABGR8888:
        format = VIRGL_FORMAT_R8G8B8A8_UNORM;
        opaque = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_XBGR8888;
        break;
    default:
        return false;
    }
    if (buffer->width <= 0 || buffer->height <= 0 ||
        (int64_t)buffer->width * 4 > buffer->stride)
        return false;
    struct texture *texture =
        get_texture(gpu, node->surface, buffer->width, buffer->height, format);
    if (!texture || !upload(texture, shm))
        return false;
    EMIT(gpu, CREATE_OBJECT, SAMPLER_VIEW, VIEW, texture->bo.resource, format,
         0, 0,
         VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_R(0) |
             VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_G(1) |
             VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_B(2) |
             VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_A(opaque ? 5 : 3));
    EMIT(gpu, SET_SAMPLER_VIEWS, NULL, VIRGL_SHADER_FRAGMENT, 0, VIEW);
    EMIT(gpu, BIND_SAMPLER_STATES, NULL, VIRGL_SHADER_FRAGMENT, 0,
         node->needs_filtering ? LINEAR : NEAREST);
    return true;
}

static struct vertex corner(struct weston_paint_node *node, int x, int y) {
    struct weston_mode *mode = node->output->current_mode;
    struct vertex v = {.x = 2.0f * x / mode->width - 1.0f,
                       .y = 2.0f * y / mode->height - 1.0f};
    if (!node->draw_solid) {
        struct weston_coord uv = weston_matrix_transform_coord(
            &node->output_to_buffer_matrix, weston_coord(x, y));
        struct weston_buffer *buffer = node->surface->buffer_ref.buffer;
        v.s = uv.x / buffer->width;
        v.t = uv.y / buffer->height;
    }
    return v;
}

/* A draw must keep its vertices until the device has consumed the frame.
 * Inline writes to the same range can overwrite earlier draws on hosts
 * which defer execution. Pack damage into a single upload per scanout. */
static bool append_draw(struct aether_gpu *gpu, struct weston_paint_node *node,
                        pixman_region32_t *region) {
    if (!node->simple_transform || !node->surf_xform_valid ||
        node->surf_xform.transform || node->need_hole)
        return false;
    int count;
    const pixman_box32_t *rects = pixman_region32_rectangles(region, &count);
    size_t stride = sizeof(struct vertex) * 6;
    if ((size_t)count > (UINT32_MAX - gpu->vertices.size) / stride)
        return false;
    struct draw *draw = wl_array_add(&gpu->draws, sizeof(*draw));
    if (!draw)
        return false;
    draw->node = node;
    draw->first = gpu->vertices.size / sizeof(struct vertex);
    draw->count = count * 6;
    struct vertex *v = wl_array_add(&gpu->vertices, count * stride);
    if (!v)
        return false;
    for (int i = 0; i < count; ++i, v += 6) {
        const pixman_box32_t *rect = &rects[i];
        v[0] = corner(node, rect->x1, rect->y1);
        v[1] = v[3] = corner(node, rect->x2, rect->y1);
        v[2] = v[4] = corner(node, rect->x1, rect->y2);
        v[5] = corner(node, rect->x2, rect->y2);
    }
    return true;
}

static bool upload_vertices(struct aether_gpu *gpu, struct drmdrv_buffer *bo) {
    size_t bytes = gpu->vertices.size;
    if (!bytes)
        return true;
    if (bytes > bo->pitch) {
        struct drmdrv_buffer next;
        size_t length =
            gpu->vertices.alloc <= UINT32_MAX ? gpu->vertices.alloc : bytes;
        if (drmdrv_buffer_create(gpu->drm, length / sizeof(uint32_t), 1,
                                 AETHER_DISPLAY_FORMAT_XRGB8888, &next, NULL))
            return false;
        if (resource(gpu, &next, PIPE_BUFFER, VIRGL_FORMAT_R8_UNORM,
                     VIRGL_BIND_VERTEX_BUFFER, 0)) {
            drmdrv_buffer_destroy(gpu->drm, next.handle);
            return false;
        }
        if (bo->handle)
            drmdrv_buffer_destroy(gpu->drm, bo->handle);
        *bo = next;
    }
    memcpy((void *)bo->address, gpu->vertices.data, bytes);
    struct aether_display_transfer transfer = {.buffer = bo->identifier,
                                               .direction =
                                                   AETHER_DISPLAY_TO_HOST,
                                               .w = bytes,
                                               .h = 1,
                                               .d = 1};
    if (drmdrv_transfer(gpu->drm, &transfer))
        return false;
    EMIT(gpu, SET_VERTEX_BUFFERS, NULL, sizeof(struct vertex), 0, bo->resource);
    return true;
}

static bool draw(struct aether_gpu *gpu, const struct draw *item) {
    struct weston_paint_node *node = item->node;
    if (!node->draw_solid && !bind_texture(gpu, node))
        return false;
    struct weston_solid_buffer_values color = {1, 1, 1, 1};
    if (node->draw_solid)
        color = node->solid;
    float a = node->alpha;
    EMIT(gpu, BIND_SHADER, NULL, node->draw_solid ? FS_COLOR : FS_TEXTURE,
         VIRGL_SHADER_FRAGMENT);
    EMIT(gpu, SET_CONSTANT_BUFFER, NULL, VIRGL_SHADER_FRAGMENT, 0,
         bits(a * color.r), bits(a * color.g), bits(a * color.b),
         bits(a * color.a));
    EMIT(gpu, DRAW_VBO, NULL, item->first, item->count, MESA_PRIM_TRIANGLES, 0,
         1, 0, 0, 0, 0, item->first, item->first + item->count - 1, 0);
    if (!node->draw_solid) {
        EMIT(gpu, SET_SAMPLER_VIEWS, NULL, VIRGL_SHADER_FRAGMENT, 0, 0);
        EMIT(gpu, DESTROY_OBJECT, SAMPLER_VIEW, VIEW);
    }
    return !gpu->error;
}

bool aether_gpu_repaint(struct weston_output *base, void *data,
                        pixman_region32_t *damage) {
    if (!base->backend || base->backend->backend_type != WESTON_BACKEND_DRM)
        return false;
    struct aether_output *out = container_of(base, struct aether_output, base);
    struct aether_frame *frame = data;
    struct aether_gpu *gpu = out->gpu;
    frame->gpu_rendered = false;
    if (!gpu || !frame->buffer.resource)
        return false;
    if (gpu->error)
        goto fallback;
    gpu->draws.size = gpu->vertices.size = 0;
    bool complete = true, textured = false;
    struct weston_paint_node *node;
    pixman_region32_t region;
    pixman_region32_init(&region);
    wl_list_for_each_reverse(node, &base->paint_node_z_order_list,
                             z_order_link) {
        if (node->plane != &base->primary_plane || node->is_fully_transparent)
            continue;
        pixman_region32_intersect(&region, &node->visible, damage);
        if (!pixman_region32_not_empty(&region))
            continue;
        weston_region_global_to_output(&region, base, &region);
        if (!append_draw(gpu, node, &region)) {
            complete = false;
            break;
        }
        textured |= !node->draw_solid;
    }
    pixman_region32_fini(&region);
    if (!complete || !upload_vertices(gpu, &frame->vertices))
        goto fallback;
    float w = out->mode.width * 0.5f, h = out->mode.height * 0.5f;
    EMIT(gpu, CREATE_OBJECT, SURFACE, TARGET, frame->buffer.resource,
         VIRGL_FORMAT_B8G8R8X8_UNORM, 0, 0);
    EMIT(gpu, SET_FRAMEBUFFER_STATE, NULL, 1, 0, TARGET);
    EMIT(gpu, SET_VIEWPORT_STATE, NULL, 0, bits(w), bits(h), bits(0.5f),
         bits(w), bits(h), bits(0.5f));
    struct draw *item;
    wl_array_for_each(item, &gpu->draws) {
        if (!draw(gpu, item)) {
            complete = false;
            break;
        }
    }
    EMIT(gpu, DESTROY_OBJECT, SURFACE, TARGET);
    if (submit(gpu)) {
        weston_log("VirGL batch failed (%d)\n", gpu->error);
        goto fallback;
    }
    if (!complete)
        goto fallback;
    if (weston_output_has_renderer_capture_tasks(base) &&
        aether_gpu_transfer(gpu->drm, &frame->buffer, AETHER_DISPLAY_FROM_HOST))
        goto fallback;
    if (textured && !gpu->announced) {
        weston_log("VirGL composited Wayland buffers on %s\n", base->name);
        gpu->announced = true;
    }
    frame->gpu_rendered = true;
    return true;
fallback:
    /* The CPU copy is stale after rendering directly to a scanout resource. */
    pixman_region32_copy(damage, &base->region);
    return false;
}
