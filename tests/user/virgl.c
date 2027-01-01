/* What a program asks a machine before it decides to render on it, and the
 * first thing it asks once it has decided. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <drmdrv.h>
#include <gpu/virtio-gpu/drm.h>
#include <stdbool.h>

/* Enough for the description this machine's device has, with room to spare: a
 * capset is capped at 4 KiB by the protocol, and a buffer larger than the
 * description is how a caller finds out the description's length without having
 * been told it first. */
#define CAPSET_LIMIT 4096U

/* The side of the texture the resource is made of. */
#define TEXTURE_SIDE 64U

/* The two bytes the round trip is asked about. */
#define TRANSFER_FIRST 0x5AU
#define TRANSFER_SECOND 0xA5U
/* The length of the command stream the submission is checked with. */
#define SUBMIT_DWORDS 8192U
/* What the buffer is overwritten with between the two transfers. */
#define OVERWRITTEN_FIRST 0x11U
#define OVERWRITTEN_SECOND 0x22U

/* How a command in a stream a renderer submits is encoded, and the three
 * commands the drawing half of this program submits. */
#define VIRGL_CMD0(cmd, obj, len)                                              \
    ((uint32_t)(cmd) | ((uint32_t)(obj) << 8) | ((uint32_t)(len) << 16))
#define VIRGL_CCMD_CREATE_OBJECT 1U
#define VIRGL_CCMD_SET_FRAMEBUFFER_STATE 5U
#define VIRGL_CCMD_CLEAR 7U
#define VIRGL_OBJECT_NULL 0U
#define VIRGL_OBJECT_SURFACE 8U

/* Which buffers of a surface a clear is asked to clear. */
#define VIRGL_CLEAR_COLOR0 (1U << 2)

/* What the cleared target has to come back as. */
#define CLEAR_RED 0x3F800000U
#define CLEAR_GREEN 0x00000000U
#define CLEAR_BLUE 0x3F800000U
#define CLEAR_ALPHA 0x00000000U
#define CLEARED_BLUE 0xFFU
#define CLEARED_GREEN 0x00U
#define CLEARED_RED 0xFFU
/* The byte every pixel holds before the clear, so that a stream the device
 * dropped has something to leave behind. */
#define UNTOUCHED 0x5AU

static struct drmdrv drm;

static void say(const char *text) {
    (void)aether_log_print(AETHER_LOG_INFO, text, strlen(text));
}

static void value(const char *name, uint64_t number) {
    char line[96];
    size_t at = 0;
    while (*name != '\0')
        line[at++] = *name++;
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (number % 10));
        number /= 10;
    } while (number != 0);
    while (count != 0)
        line[at++] = digits[--count];
    line[at++] = '\n';
    (void)aether_log_print(AETHER_LOG_INFO, line, at);
}

static int cache_textures(void) {
    const struct {
        uint32_t format;
        uint32_t bytes_per_texel;
        uint32_t mask;
    } formats[] = {{VIRTIO_GPU_FORMAT_R32G32B32A32_FLOAT, 16, UINT32_MAX},
                   {VIRTIO_GPU_FORMAT_R32G32B32A32_UINT, 16, UINT32_MAX},
                   {VIRTIO_GPU_FORMAT_R8G8B8X8_SRGB, 4, UINT32_C(0x00ffffff)}};
    for (size_t kind = 0; kind < sizeof(formats) / sizeof(formats[0]); ++kind) {
        struct drm_virtgpu_resource_create cache = {
            .target = VIRGL_TARGET_2D,
            .format = formats[kind].format,
            .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
            .width = 1024,
            .height = 8,
            .depth = 1,
            .array_size = 1};
        int result =
            drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &cache);
        if (result != AETHER_OK)
            return result;
        struct drmdrv_buffer *buffer =
            uhashmap_get(&drm.handles, cache.bo_handle);
        const uint32_t size = 1024U * 8U * formats[kind].bytes_per_texel;
        if (buffer == NULL || buffer->size < size)
            return AETHER_FAULT;
        uint32_t *words = (uint32_t *)buffer->address;
        for (size_t i = 0; i < size / sizeof(*words); ++i)
            words[i] = kind == 0 ? UINT32_C(0x3f800000) : (uint32_t)i;
        struct drm_virtgpu_3d_transfer_to_host up = {
            .bo_handle = cache.bo_handle,
            .box = {.w = 1024, .h = 8, .d = 1},
            .stride = 1024U * formats[kind].bytes_per_texel,
            .layer_stride = size};
        result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &up);
        if (result != AETHER_OK)
            return result;
        memset(words, 0, size);
        struct drm_virtgpu_3d_transfer_from_host down = {
            .bo_handle = cache.bo_handle,
            .box = up.box,
            .stride = up.stride,
            .layer_stride = up.layer_stride};
        result =
            drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &down);
        if (result != AETHER_OK)
            return result;
        /* RGBX's unused channel need not survive a host texture transfer. */
        for (size_t i = 0; i < size / sizeof(*words); ++i)
            if ((words[i] & formats[kind].mask) !=
                ((kind == 0 ? UINT32_C(0x3f800000) : (uint32_t)i) &
                 formats[kind].mask))
                return AETHER_FAULT;
        struct drm_gem_close close = {.handle = cache.bo_handle};
        result = drmdrv_ioctl(&drm, DRM_IOCTL_GEM_CLOSE, &close);
        if (result != AETHER_OK)
            return result;
    }
    say("virgl: float, integer and sRGB texture transfers passed\n");
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "display/0", UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    int result = drmdrv_open(&drm, (aether_handle_t)endpoint, 1);
    drm.driver_ioctl = virtgpu_drm_ioctl;
    if (result != AETHER_OK)
        return result;

    /* What the machine is, asked before anything is fetched from it, which is
     * the order a renderer asks in. */
    uint64_t features = 0;
    result =
        drmdrv_parameter(&drm, AETHER_DISPLAY_PARAM_3D_FEATURES, &features);
    if (result != AETHER_OK) {
        say("virgl: the machine would not say what it is\n");
        return result;
    }
    if (features == 0) {
        say("virgl: this machine has no renderer\n");
        return AETHER_NOT_SUPPORTED;
    }

    static uint8_t blob[CAPSET_LIMIT];
    struct drmdrv_renderer renderer;
    size_t written = 0;
    result = drmdrv_capset(&drm, 0, &renderer, blob, sizeof(blob), &written);
    if (result != AETHER_OK) {
        say("virgl: this machine has no renderer\n");
        return result;
    }
    /* The two numbers have to agree with each other and with what arrived. */
    if (renderer.bytes == 0 || renderer.bytes > sizeof(blob) ||
        written != renderer.bytes) {
        say("virgl: the description did not arrive whole\n");
        return AETHER_FAULT;
    }
    /* And it has to be a description rather than the memory it landed in. */
    bool varying = false;
    for (size_t index = 1; index < renderer.bytes; ++index) {
        if (blob[index] != blob[0]) {
            varying = true;
            break;
        }
    }
    if (!varying) {
        say("virgl: the description is uniform\n");
        return AETHER_FAULT;
    }
    /* And the same description asked for the way a renderer asks for it: the
     * ioctl the uapi defines, which is the shape Mesa's virgl driver calls and
     * the reason any of this exists. */
    static uint8_t through_ioctl[CAPSET_LIMIT];
    struct drm_virtgpu_get_caps caps = {
        .cap_set_id = DRM_VIRTGPU_CAPSET_VIRGL,
        .cap_set_ver = renderer.version,
        .addr = (uint64_t)(uintptr_t)through_ioctl,
        .size = (uint32_t)sizeof(through_ioctl)};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_GET_CAPS, &caps);
    if (result != AETHER_OK) {
        say("virgl: the uapi ioctl did not answer\n");
        return result;
    }
    if (memcmp(through_ioctl, blob, renderer.bytes) != 0) {
        say("virgl: the uapi ioctl answered differently\n");
        return AETHER_FAULT;
    }
    result = cache_textures();
    if (result != AETHER_OK) {
        say("virgl: GPU cache texture regression failed\n");
        return result;
    }
    /* A version the device does not have is refused rather than answered with
     * the older description, because a caller that asked for a newer renderer
     * and was handed the older one would compile its command stream against
     * something the device is not -- which is worse than being told no. */
    struct drm_virtgpu_get_caps newer = caps;
    newer.cap_set_ver = renderer.version + 1;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_GET_CAPS, &newer) == AETHER_OK) {
        say("virgl: a version the device does not have was answered\n");
        return AETHER_FAULT;
    }
    /* The rest of what a renderer asks, and each answer is a fact about the
     * machine rather than about the request. */
    uint64_t capsets = 0;
    result = drmdrv_parameter(&drm, AETHER_DISPLAY_PARAM_SUPPORTED_CAPSET_IDS,
                              &capsets);
    if (result != AETHER_OK) {
        say("virgl: the machine would not say which renderers it has\n");
        return result;
    }
    if ((capsets & (UINT64_C(1) << DRM_VIRTGPU_CAPSET_VIRGL)) == 0) {
        say("virgl: the renderer it described is not one it accepts\n");
        return AETHER_FAULT;
    }
    /* Whether a client may name a context of its own, which is the answer that
     * changes what a renderer *does* rather than only what it knows. */
    uint64_t contexts = 0;
    result =
        drmdrv_parameter(&drm, AETHER_DISPLAY_PARAM_CONTEXT_INIT, &contexts);
    if (result != AETHER_OK || contexts != 1) {
        say("virgl: the machine does not offer contexts of one's own\n");
        return AETHER_FAULT;
    }
    /* And a question the machine has not been taught is refused rather than
     * answered with a zero, so that a caller cannot read "not implemented" as
     * "not here" -- which are the two things it is trying to tell apart. */
    if (drmdrv_parameter(&drm, UINT32_C(0x7fffffff), &capsets) == AETHER_OK) {
        say("virgl: a question the machine never learned was answered\n");
        return AETHER_FAULT;
    }
    /* The same question the way a driver really asks it. */
    uint64_t asked = 0;
    struct drm_virtgpu_getparam getparam = {.param = VIRTGPU_PARAM_3D_FEATURES,
                                            .value =
                                                (uint64_t)(uintptr_t)&asked};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_GETPARAM, &getparam);
    if (result != AETHER_OK || asked != features) {
        say("virgl: the uapi ioctl described a different machine\n");
        return AETHER_FAULT;
    }
    /* The work path, which is everything the description does not touch. */
    struct drm_virtgpu_resource_create texture = {
        .target = VIRGL_TARGET_2D,
        .format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
        .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
        .width = TEXTURE_SIDE,
        .height = TEXTURE_SIDE,
        /* One layer, one mip level, one sample: the shape of a plain 2D
           texture, and the only shape in which the fields are all non-zero as
           the device requires. */
        .depth = 1,
        .array_size = 1,
        .last_level = 0,
        .nr_samples = 0,
        .bo_handle = 0};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &texture);
    if (result != AETHER_OK) {
        say("virgl: the machine would not make a resource of a buffer\n");
        return result;
    }
    if (texture.bo_handle == 0 || texture.res_handle == 0) {
        say("virgl: a resource was made with no name to it\n");
        return AETHER_FAULT;
    }
    /* Both names, asked about through the resource. */
    struct drm_virtgpu_resource_info info = {.res_handle = texture.res_handle};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &info);
    if (result != AETHER_OK) {
        say("virgl: a resource could not be looked back up\n");
        return result;
    }
    if (info.bo_handle != texture.bo_handle ||
        info.res_handle != texture.res_handle) {
        say("virgl: the resource resolved to a different buffer\n");
        return AETHER_FAULT;
    }
    /* Legacy RESOURCE_CREATE allocations are non-blob resources. The last
     * UAPI field reports the blob memory type, not a pixel stride. */
    if (info.blob_mem != 0 || info.size < TEXTURE_SIDE * TEXTURE_SIDE * 4U) {
        say("virgl: the resource is smaller than the texture in it\n");
        return AETHER_FAULT;
    }
    /* The same question from the other end, and the answer has to agree: a
     * caller holding only the buffer reaches the resource through it, and a
     * table that could be walked one way and not the other would strand whoever
     * came in by the other door. */
    struct drm_virtgpu_resource_info by_buffer = {.bo_handle =
                                                      texture.bo_handle};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &by_buffer);
    if (result != AETHER_OK || by_buffer.res_handle != texture.res_handle ||
        by_buffer.size != info.size) {
        say("virgl: a buffer did not find the resource made from it\n");
        return AETHER_FAULT;
    }
    /* A second texture, because the first could have been a constant rather
     * than an allocation. */
    struct drm_virtgpu_resource_create second = texture;
    second.bo_handle = 0;
    second.res_handle = 0;
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &second);
    if (result != AETHER_OK) {
        say("virgl: a second resource could not be made\n");
        return result;
    }
    if (second.res_handle == texture.res_handle ||
        second.bo_handle == texture.bo_handle) {
        say("virgl: two resources were given the same name\n");
        return AETHER_FAULT;
    }
    /* And the refusals, which are half of what makes the answers above worth
     * anything. */
    struct drm_virtgpu_resource_create unsupported = texture;
    unsupported.bo_handle = 0;
    unsupported.res_handle = 0;
    unsupported.format = 0;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &unsupported) ==
        AETHER_OK) {
        say("virgl: a format the screen cannot read was accepted\n");
        return AETHER_FAULT;
    }
    struct drm_virtgpu_resource_create empty = texture;
    empty.bo_handle = 0;
    empty.res_handle = 0;
    empty.width = 0;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &empty) ==
        AETHER_OK) {
        say("virgl: a texture with no width was accepted\n");
        return AETHER_FAULT;
    }

    /* The round trip, which is the claim everything above has been leading to:
     * pixels written by this program, read by the device, and written back. */
    struct drmdrv_buffer window;
    void *pixels = NULL;
    result =
        drmdrv_buffer_create(&drm, TEXTURE_SIDE, TEXTURE_SIDE,
                             AETHER_DISPLAY_FORMAT_XRGB8888, &window, &pixels);
    if (result != AETHER_OK || pixels == NULL) {
        say("virgl: no buffer could be made to transfer through\n");
        return result != AETHER_OK ? result : AETHER_FAULT;
    }
    struct drm_virtgpu_resource_create over = texture;
    over.bo_handle = window.handle;
    over.res_handle = 0;
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &over);
    if (result != AETHER_OK) {
        say("virgl: a buffer could not be made into a resource\n");
        return result;
    }
    if (over.bo_handle != window.handle) {
        say("virgl: a named buffer was not the one used\n");
        return AETHER_FAULT;
    }
    uint8_t *bytes = (uint8_t *)pixels;
    for (size_t index = 0; index < window.size; ++index)
        bytes[index] = (index & 1U) != 0 ? TRANSFER_SECOND : TRANSFER_FIRST;
    struct drm_virtgpu_3d_box whole = {
        .x = 0, .y = 0, .z = 0, .w = TEXTURE_SIDE, .h = TEXTURE_SIDE, .d = 1};
    struct drm_virtgpu_3d_transfer_to_host up = {
        .bo_handle = window.handle, .box = whole, .level = 0, .offset = 0};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &up);
    if (result != AETHER_OK) {
        say("virgl: the machine would not take the pixels up\n");
        return result;
    }
    /* Overwritten rather than wiped, and with a third byte neither of the first
     * two is. */
    for (size_t index = 0; index < window.size; ++index)
        bytes[index] =
            (index & 1U) != 0 ? OVERWRITTEN_SECOND : OVERWRITTEN_FIRST;
    struct drm_virtgpu_3d_transfer_from_host down = {
        .bo_handle = window.handle, .box = whole, .level = 0, .offset = 0};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &down);
    if (result != AETHER_OK) {
        say("virgl: the machine would not bring the pixels back\n");
        return result;
    }
    size_t differ = 0;
    size_t first = 0;
    bool seen = false;
    for (size_t index = 0; index < window.size; ++index) {
        uint8_t expected = (index & 1U) != 0 ? TRANSFER_SECOND : TRANSFER_FIRST;
        if (bytes[index] != expected) {
            ++differ;
            if (!seen) {
                seen = true;
                first = index;
            }
        }
    }
    if (differ != 0) {
        size_t untouched = 0;
        for (size_t index = 0; index < window.size; ++index) {
            uint8_t overwrite =
                (index & 1U) != 0 ? OVERWRITTEN_SECOND : OVERWRITTEN_FIRST;
            if (bytes[index] == overwrite)
                ++untouched;
        }
        value("virgl: bytes that came back wrong ", differ);
        value("virgl: the first of them at ", first);
        value("virgl: still the later pattern ", untouched);
        value("virgl: of them all zero ",
              window.size - untouched - (window.size - differ));
        value("virgl: out of ", window.size);
        say("virgl: what came back is not what went up\n");
        return AETHER_FAULT;
    }
    /* And a box that does not fit is refused, which is what keeps the check
     * above from passing for the wrong reason: a device that ignored the box
     * and copied the whole resource every time would satisfy every comparison
     * so far. */
    struct drm_virtgpu_3d_transfer_to_host over_big = up;
    over_big.box.w = TEXTURE_SIDE * 2U;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &over_big) ==
        AETHER_OK) {
        say("virgl: a box larger than the resource was taken\n");
        return AETHER_FAULT;
    }
    struct drm_virtgpu_3d_transfer_to_host past_end = up;
    past_end.box.y = TEXTURE_SIDE;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &past_end) ==
        AETHER_OK) {
        say("virgl: a box past the end of the resource was taken\n");
        return AETHER_FAULT;
    }

    /* The command stream, which is what everything above exists for. */
    uint32_t *stream = (uint32_t *)pixels;
    size_t dwords = window.size / sizeof(uint32_t) - 4U;
    for (size_t index = 0; index < dwords; ++index)
        stream[index] = 0;
    struct drm_virtgpu_execbuffer run = {
        .flags = 0,
        .size = (uint32_t)(dwords * sizeof(uint32_t)),
        .command = (uint64_t)(uintptr_t)stream,
        .bo_handles = 0,
        .num_bo_handles = 0,
        .fence_fd = -1,
        .ring_idx = 0,
        .syncobj_stride = 0,
        .num_in_syncobjs = 0,
        .num_out_syncobjs = 0,
        .in_syncobjs = 0,
        .out_syncobjs = 0};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_EXECBUFFER, &run);
    if (result != AETHER_OK) {
        say("virgl: the machine would not take a command stream\n");
        return result;
    }
    /* Adjacent ranges carry separate fence points. Confirm that waiting for
     * the first never consumes the second or loses its completion. */
    struct aether_display_submit queued = {
        .buffer = window.identifier,
        .length = sizeof(*stream),
        .flags = AETHER_DISPLAY_SUBMIT_APPEND | AETHER_DISPLAY_SUBMIT_FENCE};
    uint64_t first_sequence = drm.queued + 1;
    result = drmdrv_submit(&drm, &queued);
    if (result)
        return result;
    queued.offset += queued.length;
    result = drmdrv_submit(&drm, &queued);
    if (result)
        return result;
    if (drm.queued != first_sequence + 1 || !drm.progress)
        return AETHER_FAULT;
    result = drmdrv_wait_sequence(&drm, first_sequence, 0);
    if (result != AETHER_OK && result != AETHER_BUSY)
        return result;
    if (drmdrv_wait_sequence(&drm, first_sequence, AETHER_WAIT_FOREVER) ||
        drmdrv_wait_sequence(&drm, drm.queued, AETHER_WAIT_FOREVER) ||
        drmdrv_wait_sequence(&drm, first_sequence, 0))
        return AETHER_FAULT;
    say("virgl: ordered GPU fence completions passed\n");

    /* And the same stream out of memory that is not a buffer, which is where a
     * renderer really builds one: Mesa assembles its stream in an ordinary
     * allocation and hands the address to the ioctl. */
    static uint32_t from_heap[SUBMIT_DWORDS];
    struct drm_virtgpu_execbuffer heap = run;
    heap.command = (uint64_t)(uintptr_t)from_heap;
    heap.size = (uint32_t)sizeof(from_heap);
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_EXECBUFFER, &heap);
    if (result != AETHER_OK) {
        say("virgl: the machine would not take a stream from heap memory\n");
        return result;
    }

    /* And a stream that has to *change* something, which is the one claim the
     * two above cannot make. */
    for (size_t index = 0; index < window.size; ++index)
        bytes[index] = UNTOUCHED;
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &up);
    if (result != AETHER_OK) {
        say("virgl: the machine would not take the target's pixels up\n");
        return result;
    }
    uint32_t *draw = (uint32_t *)pixels;
    size_t at = 0;
    /* The surface: a handle for the framebuffer state to name it by, the
     * resource it is a face of, the format it holds, and the level and layer
     * range -- the one level and the one layer a plain 2D target has. */
    draw[at++] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, 5);
    draw[at++] = 1;
    draw[at++] = over.res_handle;
    draw[at++] = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    draw[at++] = 0;
    draw[at++] = 0;
    /* Which surface is drawn into: one colour buffer, which is the handle
     * above, and no depth surface -- the clear below names the same set. */
    draw[at++] =
        VIRGL_CMD0(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, VIRGL_OBJECT_NULL, 3);
    draw[at++] = 1;
    draw[at++] = 0;
    draw[at++] = 1;
    /* The colour as four floats written as their bits, then a depth as a double
     * and a stencil. */
    draw[at++] = VIRGL_CMD0(VIRGL_CCMD_CLEAR, VIRGL_OBJECT_NULL, 8);
    draw[at++] = VIRGL_CLEAR_COLOR0;
    draw[at++] = CLEAR_RED;
    draw[at++] = CLEAR_GREEN;
    draw[at++] = CLEAR_BLUE;
    draw[at++] = CLEAR_ALPHA;
    draw[at++] = 0;
    draw[at++] = 0;
    draw[at++] = 0;
    struct drm_virtgpu_execbuffer render = run;
    render.command = (uint64_t)(uintptr_t)draw;
    render.size = (uint32_t)(at * sizeof(uint32_t));
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_EXECBUFFER, &render);
    if (result != AETHER_OK) {
        say("virgl: the machine would not take a stream that draws\n");
        return result;
    }
    /* Wiped before the readback, and with a byte none of the three colours in
     * play is: what comes back is either the cleared colour, or this, or
     * whatever the transfer above left -- and those are three different
     * outcomes worth telling apart. */
    for (size_t index = 0; index < window.size; ++index)
        bytes[index] = OVERWRITTEN_SECOND;
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &down);
    if (result != AETHER_OK) {
        say("virgl: the machine would not bring the target's pixels back\n");
        return result;
    }
    /* Every pixel and all three of the bytes the format stores it in. */
    size_t wrong = 0;
    size_t first_wrong = 0;
    bool found = false;
    for (size_t pixel = 0; pixel < window.size / 4U; ++pixel) {
        const uint8_t *colours = bytes + pixel * 4U;
        if (colours[0] != CLEARED_BLUE || colours[1] != CLEARED_GREEN ||
            colours[2] != CLEARED_RED) {
            ++wrong;
            if (!found) {
                found = true;
                first_wrong = pixel;
            }
        }
    }
    if (wrong != 0) {
        /* What the first wrong pixel holds, byte by byte, so that a failure
         * says which of the three outcomes it is rather than only that it is
         * not the right one. */
        const uint8_t *sample = bytes + first_wrong * 4U;
        value("virgl: pixels not the cleared colour ", wrong);
        value("virgl: of pixels ", window.size / 4U);
        value("virgl: the first of them at ", first_wrong);
        value("virgl: its blue byte ", sample[0]);
        value("virgl: its green byte ", sample[1]);
        value("virgl: its red byte ", sample[2]);
        size_t untouched = 0;
        for (size_t index = 0; index < window.size; ++index)
            if (bytes[index] == UNTOUCHED)
                ++untouched;
        value("virgl: bytes still as they went up ", untouched);
        say("virgl: the stream was taken and drew nothing\n");
        return AETHER_FAULT;
    }

    /* The two ends of a buffer's life, through the uapi's own requests: the
     * offset `mmap` is called with, the wait that follows a submission, and the
     * handle given back. */
    struct drm_virtgpu_map map = {.handle = window.handle};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_MAP, &map);
    if (result != AETHER_OK || map.offset != (uint64_t)(uintptr_t)pixels) {
        say("virgl: a buffer mapped somewhere other than its pixels\n");
        return AETHER_FAULT;
    }
    /* `WAIT` is answered at once, and that is the honest answer rather than a
     * stub: every submission is run to completion before the request that
     * carried it is answered, so there is never anything in flight to wait for.
     */
    struct drm_virtgpu_3d_wait wait = {.handle = window.handle, .flags = 0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_WAIT, &wait) != AETHER_OK) {
        say("virgl: a buffer that is not busy could not be waited on\n");
        return AETHER_FAULT;
    }
    struct drm_virtgpu_3d_wait absent = {.handle = 0x7fffffffU, .flags = 0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_WAIT, &absent) == AETHER_OK) {
        say("virgl: a buffer that was never made could be waited on\n");
        return AETHER_FAULT;
    }
    /* And the handle given back, which is how a renderer ends a resource's
     * life: the second texture is released and the name that named it stops
     * resolving. */
    struct drm_gem_close release = {.handle = second.bo_handle, .pad = 0};
    result = drmdrv_ioctl(&drm, DRM_IOCTL_GEM_CLOSE, &release);
    if (result != AETHER_OK) {
        say("virgl: a buffer could not be given back\n");
        return result;
    }
    struct drm_virtgpu_resource_info gone = {.bo_handle = second.bo_handle};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &gone) ==
        AETHER_OK) {
        say("virgl: a buffer that was given back could still be found\n");
        return AETHER_FAULT;
    }

    /* Legacy Mesa fences can keep more than 256 resources cached at once. */
    uint32_t handles[513];
    for (unsigned int round = 0; round < 2; ++round) {
        for (unsigned int index = 0; index < 513; ++index) {
            struct drm_virtgpu_resource_create fence = {
                .target = 0,
                .format = VIRTIO_GPU_FORMAT_R8_UNORM,
                .bind = 1U << 17,
                .width = 8,
                .height = 1,
                .size = 8};
            result =
                drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &fence);
            if (result != AETHER_OK) {
                say("virgl: cached fence resources could not grow\n");
                return result;
            }
            handles[index] = fence.bo_handle;
        }
        for (unsigned int index = 513; index-- != 0;) {
            struct drm_virtgpu_resource_info fence_info = {.bo_handle =
                                                               handles[index]};
            result = drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_INFO,
                                  &fence_info);
            if (result != AETHER_OK || fence_info.res_handle == 0)
                return AETHER_FAULT;
            struct drm_gem_close close = {.handle = handles[index]};
            result = drmdrv_ioctl(&drm, DRM_IOCTL_GEM_CLOSE, &close);
            if (result != AETHER_OK)
                return result;
        }
    }
    say("virgl: cached fence resources grew and were reclaimed twice\n");

    value("virgl: renderer version ", renderer.version);
    value("virgl: renderer describes itself in bytes ", renderer.bytes);
    value("virgl: resource handles out ", texture.res_handle);
    value("virgl: bytes carried both ways ", window.size);
    value("virgl: command stream bytes ", dwords * sizeof(uint32_t));
    value("virgl: stream from heap bytes ", sizeof(from_heap));
    say("virgl: the machine described its renderer to a client\n");
    return AETHER_OK;
}
