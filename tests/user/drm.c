/* A compositor's first ten minutes, against the DRM library. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <drmdrv.h>
#include <gpu/virtio-gpu/drm.h>
#include <stdbool.h>

/* How long to wait for the device to report that a flip has happened. */
#define FLIP_TIMEOUT_NS INT64_C(5000000000)

/* How far the time an event carries may be from the time it was read. */
#define FLIP_STAMP_WINDOW_NS INT64_C(1000000000)
#define SETTLE_YIELDS 4096U
#define EVENT_STRESS_COUNT 48U

/* What the caller is told a flip was, which is DRM's way of letting a
 * compositor keep its own bookkeeping: the number comes back untouched, and
 * matching it is how this program knows the event is its own. */
#define FLIP_MARK UINT64_C(0xC0FFEE)

static struct drmdrv drm;

/* The picture, as a function of where a pixel is. */
static void paint(void *pixels, uint32_t pitch, uint32_t width, uint32_t height,
                  bool inverted) {
    uint32_t *words = pixels;
    size_t stride = pitch / 4U;
    for (uint32_t row = 0; row < height; ++row) {
        uint32_t down = height > 1U ? row * 255U / (height - 1U) : 0U;
        for (uint32_t column = 0; column < width; ++column) {
            uint32_t across = width > 1U ? column * 255U / (width - 1U) : 0U;
            uint32_t red = inverted ? 255U - across : across;
            uint32_t green = inverted ? 255U - down : down;
            uint32_t blue = inverted ? 0xC0U : 0x20U;
            words[(size_t)row * stride + column] =
                (red << 16) | (green << 8) | blue;
        }
    }
}

static void say(const char *text, size_t length) {
    (void)aether_log_print(AETHER_LOG_INFO, text, length);
}

/* Waits for the flip to complete. */
static int await_flip(void) {
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + FLIP_TIMEOUT_NS;
    while (!drmdrv_event_count(&drm) && drmdrv_poll(&drm) == 0) {
        if (aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;
        (void)aether_yield();
    }
    struct drmdrv_event event;
    if (!drmdrv_event_read(&drm, &event))
        return AETHER_INVALID;
    if (event.status != AETHER_OK || event.type != 2U ||
        event.user_data != FLIP_MARK || event.crtc != DRMDRV_CRTC_ID)
        return AETHER_INVALID;
    /* And when it happened, which the device answers
     * `DRM_CAP_TIMESTAMP_MONOTONIC` about and a compositor reports to its
     * clients as a presentation time. */
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0)
        return AETHER_INVALID;
    uint64_t stamped = (uint64_t)event.tv_sec * UINT64_C(1000000000) +
                       (uint64_t)event.tv_usec * 1000;
    uint64_t at = (uint64_t)now;
    if (stamped > at || at - stamped > FLIP_STAMP_WINDOW_NS)
        return AETHER_INVALID;
    if (drmdrv_event_read(&drm, &event))
        return AETHER_INVALID; /* one flip was asked for, one happened */
    return AETHER_OK;
}

static int check_dpms(void) {
    uint32_t id = 0;
    uint64_t value = UINT64_MAX;
    struct drm_mode_obj_get_properties properties = {
        .props_ptr = (uint64_t)(uintptr_t)&id,
        .prop_values_ptr = (uint64_t)(uintptr_t)&value,
        .count_props = 1,
        .obj_id = DRMDRV_CONNECTOR_ID,
        .obj_type = DRM_MODE_OBJECT_ANY,
    };
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &properties) !=
            AETHER_OK ||
        properties.count_props != 1 || id != DRMDRV_PROPERTY_DPMS_ID ||
        value != DRM_MODE_DPMS_ON)
        return AETHER_FAULT;
    struct drm_mode_get_property description = {.prop_id = id};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETPROPERTY, &description) !=
            AETHER_OK ||
        memcmp(description.name, "DPMS", 5) != 0 ||
        description.flags != DRM_MODE_PROP_ENUM ||
        description.count_enum_blobs != 4)
        return AETHER_FAULT;
    struct drm_mode_connector_set_property set = {.value = DRM_MODE_DPMS_OFF,
                                                  .prop_id = id,
                                                  .connector_id =
                                                      DRMDRV_CONNECTOR_ID};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_SETPROPERTY, &set) != AETHER_OK ||
        drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &properties) !=
            AETHER_OK ||
        value != DRM_MODE_DPMS_OFF)
        return AETHER_FAULT;
    struct drm_mode_obj_set_property on = {.value = DRM_MODE_DPMS_ON,
                                           .prop_id = id,
                                           .obj_id = DRMDRV_CONNECTOR_ID,
                                           .obj_type =
                                               DRM_MODE_OBJECT_CONNECTOR};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &on) != AETHER_OK ||
        drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &properties) !=
            AETHER_OK ||
        value != DRM_MODE_DPMS_ON)
        return AETHER_FAULT;
    set.value = UINT64_MAX;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_SETPROPERTY, &set) != AETHER_INVALID)
        return AETHER_FAULT;
    return AETHER_OK;
}

static int check_event_queue_growth(uint32_t first, uint32_t second) {
    for (uint64_t index = 0; index < EVENT_STRESS_COUNT; ++index) {
        uint64_t mark = UINT64_C(0xD00000) + index;
        uint32_t framebuffer = index & 1U ? second : first;
        int result =
            drmdrv_page_flip(&drm, DRMDRV_CRTC_ID, framebuffer, NULL, mark);
        if (result != AETHER_OK)
            return result;
        int64_t deadline =
            aether_clock(AETHER_CLOCK_MONOTONIC) + FLIP_TIMEOUT_NS;
        while (drmdrv_poll(&drm) == 0) {
            if (aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                return AETHER_TIMED_OUT;
            (void)aether_yield();
        }
    }
    if (drmdrv_event_count(&drm) != EVENT_STRESS_COUNT)
        return AETHER_FAULT;
    for (uint64_t index = 0; index < EVENT_STRESS_COUNT; ++index) {
        struct drmdrv_event event;
        if (!drmdrv_event_read(&drm, &event) || event.type != 2U ||
            event.user_data != UINT64_C(0xD00000) + index ||
            event.crtc != DRMDRV_CRTC_ID)
            return AETHER_FAULT;
    }
    return drmdrv_event_count(&drm) == 0 ? AETHER_OK : AETHER_FAULT;
}

/* The card node, as a compositor reaches it: the same requests, through the
 * same codes, with the structures libdrm would fill in. */
static int check_ioctls(uint32_t width, uint32_t height,
                        uint32_t expected_framebuffers) {
    struct drm_auth magic = {0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_GET_MAGIC, &magic) != AETHER_OK ||
        magic.magic == 0)
        return AETHER_FAULT;
    uint32_t first_magic = magic.magic;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_GET_MAGIC, &magic) != AETHER_OK ||
        magic.magic != first_magic)
        return AETHER_FAULT;

    struct drm_version version = {.name_len = 0};
    char name[32];
    version.name_len = sizeof(name);
    version.name = (uint64_t)(uintptr_t)name;
    int result = drmdrv_ioctl(&drm, DRM_IOCTL_VERSION, &version);
    if (result != AETHER_OK)
        return result;
    if (version.version_major != DRMDRV_VERSION_MAJOR ||
        version.version_minor != DRMDRV_VERSION_MINOR)
        return AETHER_FAULT;
    /* The name is not a label and this is not checking that the device said
     * something. */
    if (version.name_len != 10U || memcmp(name, "virtio_gpu", 10U) != 0)
        return AETHER_FAULT;
    /* And the room libdrm actually gives on its second call, which is the shape
     * this check exists to keep. */
    char tight[11];
    struct drm_version exact = {.name_len = sizeof(tight) - 1U,
                                .name = (uint64_t)(uintptr_t)tight};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VERSION, &exact) != AETHER_OK)
        return AETHER_FAULT;
    tight[exact.name_len] = '\0';
    if (exact.name_len != 10U || memcmp(tight, "virtio_gpu", 11U) != 0)
        return AETHER_FAULT;
    /* A caller that gave no room is told how much it needed and nothing else,
     * which is the first phase of every one of these. */
    struct drm_version sizes = {0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VERSION, &sizes) != AETHER_OK)
        return AETHER_FAULT;
    if (sizes.name_len != 10U)
        return AETHER_FAULT;

    struct drm_get_cap capability = {.capability = DRM_CAP_DUMB_BUFFER};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_GET_CAP, &capability) != AETHER_OK)
        return AETHER_FAULT;
    if (capability.value != 1U)
        return AETHER_FAULT;
    /* A capability nobody has heard of is false rather than an error: that is
     * what a compositor relies on to probe for a feature by asking for it. */
    capability = (struct drm_get_cap){.capability = 0x7FFFU};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_GET_CAP, &capability) != AETHER_OK ||
        capability.value != 0U)
        return AETHER_FAULT;

    /* Atomic and universal planes are refused, and the refusal is the point: a
     * compositor that was told yes would build a request describing planes and
     * properties that do not exist. */
    struct drm_set_client_cap atomic = {.capability = DRM_CLIENT_CAP_ATOMIC,
                                        .value = 1};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_SET_CLIENT_CAP, &atomic) !=
        AETHER_NOT_SUPPORTED)
        return AETHER_FAULT;

    /* First phase: counts only, no arrays given. */
    struct drm_mode_card_res resources = {0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETRESOURCES, &resources) !=
        AETHER_OK)
        return AETHER_FAULT;
    if (resources.count_crtcs != 1U || resources.count_connectors != 1U ||
        resources.count_encoders != 1U)
        return AETHER_FAULT;
    if (resources.min_width != width || resources.max_height != height)
        return AETHER_FAULT;
    if (resources.count_fbs != expected_framebuffers)
        return AETHER_FAULT;

    /* Second phase: the same request with room to write the names into. */
    uint32_t *fb_ids =
        ucalloc((size_t)resources.count_fbs + 1, sizeof(*fb_ids));
    uint32_t *crtc_ids = ucalloc(resources.count_crtcs, sizeof(*crtc_ids));
    uint32_t *connector_ids =
        ucalloc(resources.count_connectors, sizeof(*connector_ids));
    uint32_t *encoder_ids =
        ucalloc(resources.count_encoders, sizeof(*encoder_ids));
    if (!fb_ids || !crtc_ids || !connector_ids || !encoder_ids) {
        ufree(fb_ids);
        ufree(crtc_ids);
        ufree(connector_ids);
        ufree(encoder_ids);
        return AETHER_NO_MEMORY;
    }
    for (uint32_t index = 0; index <= resources.count_fbs; ++index)
        fb_ids[index] = 0xDEADBEEFU;
    resources = (struct drm_mode_card_res){
        .fb_id_ptr = (uint64_t)(uintptr_t)fb_ids,
        .crtc_id_ptr = (uint64_t)(uintptr_t)crtc_ids,
        .connector_id_ptr = (uint64_t)(uintptr_t)connector_ids,
        .encoder_id_ptr = (uint64_t)(uintptr_t)encoder_ids,
        .count_fbs = resources.count_fbs + 1,
        .count_crtcs = resources.count_crtcs,
        .count_connectors = resources.count_connectors,
        .count_encoders = resources.count_encoders};
    int listed = drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETRESOURCES, &resources);
    bool listed_ok =
        listed == AETHER_OK && resources.count_fbs == expected_framebuffers &&
        fb_ids[expected_framebuffers] == 0xDEADBEEFU &&
        resources.count_crtcs == 1U && resources.count_connectors == 1U &&
        resources.count_encoders == 1U && crtc_ids[0] == DRMDRV_CRTC_ID &&
        connector_ids[0] == DRMDRV_CONNECTOR_ID &&
        encoder_ids[0] == DRMDRV_ENCODER_ID;
    uint32_t crtc_id = listed_ok ? crtc_ids[0] : 0;
    for (uint32_t index = 0; listed_ok && index < resources.count_fbs; ++index)
        listed_ok = fb_ids[index] != 0xDEADBEEFU;
    ufree(crtc_ids);
    ufree(connector_ids);
    ufree(encoder_ids);
    ufree(fb_ids);
    if (!listed_ok) {
        return listed == AETHER_OK ? AETHER_FAULT : listed;
    }

    struct drm_mode_crtc crtc = {.crtc_id = crtc_id};
    struct drm_mode_crtc_lut lut = {.crtc_id = crtc.crtc_id};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETCRTC, &crtc) != AETHER_OK ||
        crtc.gamma_size != 0 ||
        drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETGAMMA, &lut) != AETHER_OK ||
        drmdrv_ioctl(&drm, DRM_IOCTL_MODE_SETGAMMA, &lut) != AETHER_OK)
        return AETHER_FAULT;
    lut.gamma_size = 1;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETGAMMA, &lut) != AETHER_INVALID ||
        drmdrv_ioctl(&drm, DRM_IOCTL_MODE_SETGAMMA, &lut) != AETHER_INVALID)
        return AETHER_FAULT;
    lut = (struct drm_mode_crtc_lut){0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_SETGAMMA, &lut) != AETHER_NOT_FOUND)
        return AETHER_FAULT;
    struct drm_mode_get_connector connector = {.connector_id =
                                                   DRMDRV_CONNECTOR_ID};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETCONNECTOR, &connector) !=
        AETHER_OK)
        return AETHER_FAULT;
    if (connector.count_modes != 1U ||
        connector.connection != DRM_MODE_CONNECTED ||
        connector.connector_type != DRM_MODE_CONNECTOR_VIRTUAL ||
        connector.encoder_id != DRMDRV_ENCODER_ID)
        return AETHER_FAULT;
    struct drm_mode_modeinfo mode;
    connector.modes_ptr = (uint64_t)(uintptr_t)&mode;
    connector.count_modes = 1;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETCONNECTOR, &connector) !=
        AETHER_OK)
        return AETHER_FAULT;
    /* The one mode is the screen, and it is marked preferred so a compositor
     * picks it without weighing alternatives it does not have. */
    if (mode.hdisplay != (uint16_t)width || mode.vdisplay != (uint16_t)height)
        return AETHER_FAULT;
    if ((mode.type & DRM_MODE_TYPE_PREFERRED) == 0U)
        return AETHER_FAULT;

    struct drm_mode_get_encoder encoder = {.encoder_id = DRMDRV_ENCODER_ID};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETENCODER, &encoder) != AETHER_OK)
        return AETHER_FAULT;
    if (encoder.encoder_type != DRM_MODE_ENCODER_VIRTUAL ||
        encoder.crtc_id != DRMDRV_CRTC_ID || encoder.possible_crtcs != 1U)
        return AETHER_FAULT;

    /* No planes, and the answer says so rather than describing one: a
     * compositor puts a cursor on a plane, and a plane that is reported and
     * cannot be set is a cursor that never appears. */
    struct drm_mode_get_plane_res planes = {0};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_GETPLANERESOURCES, &planes) !=
        AETHER_OK)
        return AETHER_FAULT;
    if (planes.count_planes != 0U)
        return AETHER_FAULT;

    /* wlroots reads plane properties once with a type and then queries the
     * value through OBJECT_ANY. The object IDs must resolve identically. */
    struct drm_set_client_cap universal = {
        .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_SET_CLIENT_CAP, &universal) != AETHER_OK)
        return AETHER_FAULT;
    uint32_t property = 0;
    uint64_t value = 0;
    struct drm_mode_obj_get_properties properties = {
        .props_ptr = (uint64_t)(uintptr_t)&property,
        .prop_values_ptr = (uint64_t)(uintptr_t)&value,
        .count_props = 1,
        .obj_id = DRMDRV_PLANE_ID,
        .obj_type = DRM_MODE_OBJECT_ANY};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &properties) !=
            AETHER_OK ||
        properties.count_props != 1 || property != DRMDRV_PROPERTY_TYPE_ID ||
        value != DRM_PLANE_TYPE_PRIMARY)
        return AETHER_FAULT;
    properties.obj_type = DRM_MODE_OBJECT_PLANE;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &properties) !=
            AETHER_OK ||
        properties.count_props != 1 || property != DRMDRV_PROPERTY_TYPE_ID ||
        value != DRM_PLANE_TYPE_PRIMARY)
        return AETHER_FAULT;
    properties.obj_type = DRM_MODE_OBJECT_CRTC;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &properties) !=
        AETHER_NOT_FOUND)
        return AETHER_FAULT;
    universal.value = 0;
    if (drmdrv_ioctl(&drm, DRM_IOCTL_SET_CLIENT_CAP, &universal) != AETHER_OK)
        return AETHER_FAULT;

    /* A request this device does not answer says so, rather than succeeding and
     * doing nothing -- a compositor that believed a modeset had happened would
     * draw into a framebuffer nobody is scanning out. */
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_ATOMIC, &resources) !=
        AETHER_NOT_SUPPORTED)
        return AETHER_FAULT;

    /* And a resource, which is the same refusal one layer down: this machine's
     * GPU blits and does not render, so there is nothing that could draw into
     * one. */
    struct drm_virtgpu_resource_create texture = {
        .target = VIRGL_TARGET_2D,
        .format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM,
        .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
        .width = 64U,
        .height = 64U,
        .depth = 1,
        .array_size = 1};
    if (drmdrv_ioctl(&drm, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &texture) !=
        AETHER_NOT_SUPPORTED)
        return AETHER_FAULT;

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

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t scanouts = 0;
    result = drmdrv_screen(&drm, &width, &height, NULL, &scanouts);
    if (result != AETHER_OK || scanouts == 0 || width == 0 || height == 0)
        return result != AETHER_OK ? result : AETHER_INVALID;

    /* Two buffers, because one is not a flip: swapping is what a page flip is
     * for, and a device that only ever showed the same buffer could not tell
     * this check's two pictures apart. */
    struct drmdrv_buffer front;
    struct drmdrv_buffer back;
    void *front_pixels = NULL;
    void *back_pixels = NULL;
    result = drmdrv_buffer_create(&drm, width, height,
                                  AETHER_DISPLAY_FORMAT_XRGB8888, &front,
                                  &front_pixels);
    if (result != AETHER_OK)
        return result;
    result = drmdrv_buffer_create(&drm, width, height + 1,
                                  AETHER_DISPLAY_FORMAT_XRGB8888, &back,
                                  &back_pixels);
    if (result != AETHER_OK)
        return result;
    /* Names are handed out and not reused, which is what keeps a flip queued
     * against the buffer that has been given back from being taken for the one
     * that replaced it. */
    if (front.handle == back.handle || front.framebuffer == back.framebuffer ||
        front_pixels == NULL || back_pixels == NULL ||
        front.pitch != back.pitch)
        return AETHER_FAULT;
    if (front.bits != 32U || front.depth != 24U)
        return AETHER_FAULT;
    /* KMS resources enumerate registered framebuffers independently of the
     * GEM allocation. Register both buffers before testing those counts. */
    result = drmdrv_framebuffer_add(&drm, front.handle, &front.framebuffer);
    if (result != AETHER_OK)
        return result;
    struct drm_mode_fb_cmd2 frame = {
        .width = width,
        .height = height,
        .pixel_format = AETHER_DISPLAY_FORMAT_XRGB8888,
        .handles = {back.handle},
        .pitches = {back.pitch},
    };
    ++frame.pitches[0];
    if (drmdrv_ioctl(&drm, DRM_IOCTL_MODE_ADDFB2, &frame) != AETHER_INVALID)
        return AETHER_FAULT;
    frame.pitches[0] = back.pitch;
    result = drmdrv_ioctl(&drm, DRM_IOCTL_MODE_ADDFB2, &frame);
    if (result != AETHER_OK)
        return result;
    back.framebuffer = frame.fb_id;

    /* The card node, now that there is something on it to find. */
    result = check_ioctls(width, height, 2);
    if (result != AETHER_OK)
        return result;

    paint(front_pixels, front.pitch, width, height, false);
    paint(back_pixels, back.pitch, width, height, true);

    /* The modeset, which is what puts a picture on a screen that has none. */
    result = drmdrv_set_crtc(&drm, DRMDRV_CRTC_ID, front.framebuffer);
    if (result != AETHER_OK)
        return result;
    /* A second flip while the first is still in the air is refused, the way the
     * device refuses it: the compositor is the one that knows what comes next
     * and it has not said yet. */
    result = drmdrv_page_flip(&drm, DRMDRV_CRTC_ID, back.framebuffer, NULL,
                              FLIP_MARK);
    if (result != AETHER_OK)
        return result;
    if (drmdrv_page_flip(&drm, DRMDRV_CRTC_ID, front.framebuffer, NULL,
                         FLIP_MARK) != AETHER_BUSY)
        return AETHER_FAULT;
    /* A synchronous resource request can consume the scanout completion. */
    result = drmdrv_screen(&drm, NULL, NULL, NULL, NULL);
    if (result != AETHER_OK || drmdrv_wait(&drm) != AETHER_OK)
        return AETHER_FAULT;
    result = await_flip();
    if (result != AETHER_OK)
        return result;
    if (drm.staged_scanout) {
        struct drmdrv_rect damage = {width / 2, height / 2, width, height};
        if (drmdrv_page_flip(&drm, DRMDRV_CRTC_ID, back.framebuffer, &damage,
                             FLIP_MARK) != AETHER_INVALID)
            return AETHER_FAULT;
        damage.width = width - damage.x;
        damage.height = height - damage.y;
        if (drmdrv_page_flip(&drm, DRMDRV_CRTC_ID, back.framebuffer, &damage,
                             FLIP_MARK) != AETHER_OK ||
            drmdrv_screen(&drm, NULL, NULL, NULL, NULL) != AETHER_OK ||
            await_flip() != AETHER_OK)
            return AETHER_FAULT;
    }
    result = check_dpms();
    if (result != AETHER_OK)
        return result;
    result = check_event_queue_growth(front.framebuffer, back.framebuffer);
    if (result != AETHER_OK)
        return result;
    /* The flip is done, so the buffer it replaced is the caller's to give
     * back -- and the name of one that was never made is not. */
    result = drmdrv_buffer_destroy(&drm, front.handle);
    if (result != AETHER_OK)
        return result;
    if (drmdrv_buffer_destroy(&drm, front.handle) != AETHER_NOT_FOUND)
        return AETHER_FAULT;

    const char success[] = "drm: resources, dumb buffers and page flip passed";
    say(success, sizeof(success) - 1);

    /* Parking is the point: the flipped frame is what the host is about to look
     * at, and it has to still be there when it looks. */
    for (;;) {
        (void)drmdrv_poll(&drm);
        for (unsigned int index = 0; index < SETTLE_YIELDS; ++index)
            (void)aether_yield();
    }
}
