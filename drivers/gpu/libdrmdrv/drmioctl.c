#include <aether/string.h>
#include <drmdrv.h>
#include <drmioctl.h>

/* A DRM ioctl, answered. */
static uint32_t next_magic;

/* What a card node says it is, to `DRM_IOCTL_VERSION`. */

/* The size DRM states a connector in, in millimetres. */
#define DPI_NUMERATOR 254U
#define DPI_DENOMINATOR 9600U

static struct drmdrv_buffer *buffer_with_handle(struct drmdrv *drm,
                                                uint32_t handle) {
    return uhashmap_get(&drm->handles, handle);
}

static struct drmdrv_crtc *crtc_with_id(struct drmdrv *drm, uint32_t crtc) {
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index) {
        struct drmdrv_crtc *state = &drm->crtcs[index];
        if (state->used && state->id == crtc)
            return state;
    }
    return NULL;
}

/* Only registered DRM framebuffers appear in mode resource queries. */
static uint32_t framebuffer_count(struct drmdrv *drm) {
    return (uint32_t)drm->framebuffers.count;
}

/* A native client and a cdev worker use the same ioctl implementation. */
static int copy_element(struct drmdrv *drm, uint64_t address, size_t index,
                        const void *value, size_t size) {
    if (!address || !size)
        return AETHER_OK;
    if (index > (UINT64_MAX - address) / size)
        return AETHER_FAULT;
    address += index * size;
    if (drm->copy_out)
        return drm->copy_out(address, value, size);
    memcpy((void *)(uintptr_t)address, value, size);
    return AETHER_OK;
}

static int answer_string(struct drmdrv *drm, uint64_t address, uint64_t room,
                         const char *text, size_t length) {
    return copy_element(drm, address, 0, text,
                        room < length ? (size_t)room : length);
}

static int answer_version(struct drmdrv *drm, struct drm_version *version) {
    struct aether_display_identity identity;
    int result = drmdrv_identity(drm, &identity);
    if (result != AETHER_OK)
        return result;
    /* The three lengths are the strings' own and not the room the caller gave:
     * a caller asks with no room first to learn how much it needs, and a driver
     * that answered with the room it was given would be telling every caller
     * its buffer was exactly the right size. */
    size_t name_length = strlen(identity.name);
    size_t date_length = strlen(identity.date);
    size_t description_length = strlen(identity.description);
    version->version_major = DRMDRV_VERSION_MAJOR;
    version->version_minor = DRMDRV_VERSION_MINOR;
    version->version_patchlevel = DRMDRV_VERSION_PATCHLEVEL;
    if (answer_string(drm, version->name, version->name_len, identity.name,
                      name_length) != AETHER_OK ||
        answer_string(drm, version->date, version->date_len, identity.date,
                      date_length) != AETHER_OK ||
        answer_string(drm, version->desc, version->desc_len,
                      identity.description, description_length) != AETHER_OK)
        return AETHER_FAULT;
    version->name_len = name_length;
    version->date_len = date_length;
    version->desc_len = description_length;
    return AETHER_OK;
}

/* What the device can be asked for. */
static int answer_capability(struct drm_get_cap *capability) {
    switch (capability->capability) {
    case DRM_CAP_DUMB_BUFFER:
        capability->value = 1;
        break;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        capability->value = 24;
        break;
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        /* True, and it is a statement about the events rather than about this
         * answer: every flip this device reports is stamped with the machine's
         * monotonic clock at the moment the frame reached the screen. */
        capability->value = 1;
        break;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT:
        /* True, and it is a statement about the events rather than about this
         * answer: every flip this device reports names the CRTC it finished on,
         * which is the field `struct drm_event_vblank` carries it in and what
         * `pack_events` fills in. */
        capability->value = 1;
        break;
    case DRM_CAP_PRIME:
        /* Both halves, and this answer used to be no. */
        capability->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        break;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        /* There is no cursor plane: see `answer_plane_resources`. */
        capability->value = 0;
        break;
    default:
        capability->value = 0;
        break;
    }
    return AETHER_OK;
}

/* The one mode this device has: the size of the window. */
static void describe_mode(struct drmdrv *drm, struct drm_mode_modeinfo *mode) {
    *mode = (struct drm_mode_modeinfo){0};
    mode->hdisplay = (uint16_t)drm->width;
    mode->hsync_start = (uint16_t)drm->width;
    mode->hsync_end = (uint16_t)drm->width;
    mode->htotal = (uint16_t)drm->width;
    mode->vdisplay = (uint16_t)drm->height;
    mode->vsync_start = (uint16_t)drm->height;
    mode->vsync_end = (uint16_t)drm->height;
    mode->vtotal = (uint16_t)drm->height;
    /* Sixty times a second is what a window is scanned at. */
    mode->vrefresh = 60;
    mode->clock =
        (uint32_t)(((uint64_t)drm->width * drm->height * 60U) / 1000U);
    mode->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
    /* The name a compositor shows in a mode list. */
    char *name = mode->name;
    uint32_t width = drm->width;
    uint32_t height = drm->height;
    unsigned int at = 0;
    char digits[12];
    unsigned int count = 0;
    do {
        digits[count++] = (char)('0' + (width % 10U));
        width /= 10U;
    } while (width != 0 && count < sizeof(digits));
    while (count > 0 && at + 2U < DRM_MODE_NAME_MAX)
        name[at++] = digits[--count];
    if (at + 2U < DRM_MODE_NAME_MAX)
        name[at++] = 'x';
    count = 0;
    do {
        digits[count++] = (char)('0' + (height % 10U));
        height /= 10U;
    } while (height != 0 && count < sizeof(digits));
    while (count > 0 && at + 1U < DRM_MODE_NAME_MAX)
        name[at++] = digits[--count];
    name[at] = '\0';
}

/* `DRM_IOCTL_MODE_GETRESOURCES`: the names of everything on the device. */
static int answer_resources(struct drmdrv *drm,
                            struct drm_mode_card_res *resources) {
    (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
    uint32_t framebuffers = framebuffer_count(drm);
    uint32_t crtcs = 0;
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index)
        if (drm->crtcs[index].used)
            ++crtcs;

    /* What the caller offered, before it is overwritten with what there is:
     * the room each array has, which is what bounds the writing below. */
    uint32_t room_fbs = resources->count_fbs;
    uint32_t room_crtcs = resources->count_crtcs;
    uint32_t room_connectors = resources->count_connectors;
    uint32_t room_encoders = resources->count_encoders;

    resources->count_fbs = framebuffers;
    resources->count_crtcs = crtcs;
    resources->count_connectors = 1;
    resources->count_encoders = 1;
    resources->min_width = drm->width;
    resources->max_width = drm->width;
    resources->min_height = drm->height;
    resources->max_height = drm->height;

    if (resources->fb_id_ptr != 0) {
        uint32_t written = 0;
        for (struct drmdrv_framebuffer *record = drm->registered_framebuffers;
             record != NULL && written < room_fbs; record = record->next)
            if (copy_element(drm, resources->fb_id_ptr, written++, &record->id,
                             sizeof(record->id)) != AETHER_OK)
                return AETHER_FAULT;
    }
    if (resources->crtc_id_ptr != 0) {
        uint32_t written = 0;
        for (unsigned int index = 0;
             index < DRMDRV_CRTC_LIMIT && written < room_crtcs; ++index)
            if (drm->crtcs[index].used &&
                copy_element(drm, resources->crtc_id_ptr, written++,
                             &drm->crtcs[index].id,
                             sizeof(uint32_t)) != AETHER_OK)
                return AETHER_FAULT;
    }
    const uint32_t connector = DRMDRV_CONNECTOR_ID, encoder = DRMDRV_ENCODER_ID;
    if ((room_connectors &&
         copy_element(drm, resources->connector_id_ptr, 0, &connector,
                      sizeof(connector)) != AETHER_OK) ||
        (room_encoders && copy_element(drm, resources->encoder_id_ptr, 0,
                                       &encoder, sizeof(encoder)) != AETHER_OK))
        return AETHER_FAULT;
    return AETHER_OK;
}

static int answer_crtc(struct drmdrv *drm, struct drm_mode_crtc *crtc) {
    struct drmdrv_crtc *state = crtc_with_id(drm, crtc->crtc_id);
    if (state == NULL)
        return AETHER_NOT_FOUND;
    /* `set_connectors_ptr` is left alone, and that is deliberate: it is the
     * field a *set* carries and a get has none. */
    crtc->fb_id = state->framebuffer;
    crtc->x = state->x;
    crtc->y = state->y;
    crtc->gamma_size = 0;
    if (state->active) {
        (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
        describe_mode(drm, &crtc->mode);
        crtc->mode_valid = 1;
    } else {
        crtc->mode_valid = 0;
    }
    return AETHER_OK;
}

/* `DRM_IOCTL_MODE_GETCONNECTOR`, for the one connector there is. */
static int answer_connector(struct drmdrv *drm,
                            struct drm_mode_get_connector *connector) {
    if (connector->connector_id != DRMDRV_CONNECTOR_ID)
        return AETHER_NOT_FOUND;
    (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
    uint32_t room_modes = connector->count_modes;
    uint32_t room_props = connector->count_props;
    connector->encoder_id = DRMDRV_ENCODER_ID;
    connector->connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
    connector->connector_type_id = 1;
    connector->connection = DRM_MODE_CONNECTED;
    connector->mm_width =
        (uint32_t)(((uint64_t)drm->width * DPI_NUMERATOR) / DPI_DENOMINATOR);
    connector->mm_height =
        (uint32_t)(((uint64_t)drm->height * DPI_NUMERATOR) / DPI_DENOMINATOR);
    connector->subpixel = 0; /* DRM_MODE_SUBPIXEL_UNKNOWN */
    uint32_t room_encoders = connector->count_encoders;
    connector->count_encoders = 1;
    connector->count_props = 1;
    const uint32_t property = DRMDRV_PROPERTY_DPMS_ID,
                   encoder = DRMDRV_ENCODER_ID;
    uint64_t value = drm->dpms;
    if (room_props && (copy_element(drm, connector->props_ptr, 0, &property,
                                    sizeof(property)) != AETHER_OK ||
                       copy_element(drm, connector->prop_values_ptr, 0, &value,
                                    sizeof(value)) != AETHER_OK))
        return AETHER_FAULT;
    if (room_encoders && copy_element(drm, connector->encoders_ptr, 0, &encoder,
                                      sizeof(encoder)) != AETHER_OK)
        return AETHER_FAULT;
    connector->count_modes = 1;
    if (connector->modes_ptr && room_modes) {
        struct drm_mode_modeinfo mode;
        describe_mode(drm, &mode);
        return copy_element(drm, connector->modes_ptr, 0, &mode, sizeof(mode));
    }
    return AETHER_OK;
}

static int answer_encoder(struct drmdrv *drm,
                          struct drm_mode_get_encoder *encoder) {
    if (encoder->encoder_id != DRMDRV_ENCODER_ID)
        return AETHER_NOT_FOUND;
    encoder->encoder_type = DRM_MODE_ENCODER_VIRTUAL;
    encoder->crtc_id = drm->crtcs[0].used ? drm->crtcs[0].id : 0;
    /* Which CRTCs this encoder can drive, as a bit per CRTC index. There is
     * one, so the answer is one bit and it is the first. */
    encoder->possible_crtcs = 1;
    encoder->possible_clones = 0;
    return AETHER_OK;
}

/* --- The plane ------------------------------------------------------------ */

/* There is one plane, and it is the scanout. */
static bool plane_visible(const struct drmdrv *drm) {
    /* Whether a client is told about the plane at all, which is what the
     * `UNIVERSAL_PLANES` client capability decides. */
    return drm->universal_planes;
}

/* The formats a plane's framebuffers may be in, as the four-character codes DRM
 * states them in. */
static const uint32_t plane_formats[] = {
    AETHER_DISPLAY_FORMAT_XRGB8888, AETHER_DISPLAY_FORMAT_ARGB8888,
    AETHER_DISPLAY_FORMAT_XBGR8888, AETHER_DISPLAY_FORMAT_ABGR8888};

#define PLANE_FORMAT_COUNT                                                     \
    ((uint32_t)(sizeof(plane_formats) / sizeof(plane_formats[0])))

/* `DRM_IOCTL_MODE_GETPLANERESOURCES`: the names of the planes there are. */
static int answer_plane_resources(struct drmdrv *drm,
                                  struct drm_mode_get_plane_res *planes) {
    if (!plane_visible(drm)) {
        planes->count_planes = 0;
        return AETHER_OK;
    }
    uint32_t room = planes->count_planes;
    planes->count_planes = 1;
    const uint32_t id = DRMDRV_PLANE_ID;
    if (room)
        return copy_element(drm, planes->plane_id_ptr, 0, &id, sizeof(id));
    return AETHER_OK;
}

/* `DRM_IOCTL_MODE_GETPLANE`: the one plane, described. */
static int answer_plane(struct drmdrv *drm, struct drm_mode_get_plane *plane) {
    if (!plane_visible(drm) || plane->plane_id != DRMDRV_PLANE_ID)
        return AETHER_NOT_FOUND;
    struct drmdrv_crtc *crtc = crtc_with_id(drm, DRMDRV_CRTC_ID);
    bool scanning = crtc != NULL && crtc->active;
    uint32_t room = plane->count_format_types;
    plane->crtc_id = scanning ? crtc->id : 0;
    plane->fb_id = scanning ? crtc->framebuffer : 0;
    plane->possible_crtcs = 1;
    plane->gamma_size = 0;
    plane->count_format_types = PLANE_FORMAT_COUNT;
    size_t count = room < PLANE_FORMAT_COUNT ? room : PLANE_FORMAT_COUNT;
    return copy_element(drm, plane->format_type_ptr, 0, plane_formats,
                        count * sizeof(*plane_formats));
}

/* `DRM_IOCTL_MODE_SETPLANE`: puts a framebuffer on a plane, at a place. */
static int answer_set_plane(struct drmdrv *drm,
                            struct drm_mode_set_plane *set) {
    if (!plane_visible(drm))
        return AETHER_NOT_FOUND;
    if (set->plane_id != DRMDRV_PLANE_ID || set->crtc_id != DRMDRV_CRTC_ID)
        return AETHER_NOT_FOUND;
    /* Turning the plane off is asking for no framebuffer, and that is a request
     * this device can carry out: the screen goes dark, which is what `SETCRTC`
     * with no framebuffer does too. */
    if (set->fb_id == 0)
        return drmdrv_set_crtc(drm, DRMDRV_CRTC_ID, 0);
    const struct drmdrv_framebuffer *frame =
        uhashmap_get(&drm->framebuffers, set->fb_id);
    if (frame == NULL)
        return AETHER_NOT_FOUND;
    uint32_t width = frame->width != 0 ? frame->width : frame->buffer->width;
    uint32_t height =
        frame->height != 0 ? frame->height : frame->buffer->height;
    if (set->crtc_x != 0 || set->crtc_y != 0)
        return AETHER_NOT_SUPPORTED;
    if (set->crtc_w != width || set->crtc_h != height)
        return AETHER_NOT_SUPPORTED;
    if (set->src_x != 0 || set->src_y != 0)
        return AETHER_NOT_SUPPORTED;
    if (set->src_w != ((uint64_t)width << 16) ||
        set->src_h != ((uint64_t)height << 16))
        return AETHER_NOT_SUPPORTED;
    return drmdrv_set_crtc(drm, DRMDRV_CRTC_ID, set->fb_id);
}

/* --- Properties ----------------------------------------------------------- */

/* A property is a named setting an object carries, and DRM's model is that
 * everything a compositor might want to change about a connector, a CRTC or a
 * plane is one of these. */

/* The one property number this device hands out. */
#define DRMDRV_PROPERTY_TYPE DRMDRV_PROPERTY_TYPE_ID

/* One entry of an enumerated property: the number the device uses and the name
 * a compositor matches on. */
struct drmdrv_property_entry {
    uint64_t value;
    const char *name;
};

struct drmdrv_property {
    uint32_t id;
    const char *name;
    uint32_t flags;
    /* What the object carrying it has it set to. */
    uint64_t value;
    const struct drmdrv_property_entry *entries;
    uint32_t entry_count;
};

/* The values a plane's `type` may take. */
static const struct drmdrv_property_entry plane_type_entries[] = {
    {.value = DRM_PLANE_TYPE_PRIMARY, .name = "Primary"},
};

/* `type` is immutable because it is not a setting at all: a plane's type is
 * what kind of hardware it is, and no request could change it. */
static const struct drmdrv_property plane_type_property = {
    .id = DRMDRV_PROPERTY_TYPE,
    .name = "type",
    .flags = DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE,
    .value = DRM_PLANE_TYPE_PRIMARY,
    .entries = plane_type_entries,
    .entry_count = 1,
};

/* What the one plane carries. */
static const struct drmdrv_property *const plane_properties[] = {
    &plane_type_property};

static const struct drmdrv_property_entry dpms_entries[] = {
    {.value = DRM_MODE_DPMS_ON, .name = "On"},
    {.value = DRM_MODE_DPMS_STANDBY, .name = "Standby"},
    {.value = DRM_MODE_DPMS_SUSPEND, .name = "Suspend"},
    {.value = DRM_MODE_DPMS_OFF, .name = "Off"},
};
static const struct drmdrv_property dpms_property = {
    .id = DRMDRV_PROPERTY_DPMS_ID,
    .name = "DPMS",
    .flags = DRM_MODE_PROP_ENUM,
    .entries = dpms_entries,
    .entry_count = 4,
};
static const struct drmdrv_property *const connector_properties[] = {
    &dpms_property};

#define PLANE_PROPERTY_COUNT                                                   \
    ((uint32_t)(sizeof(plane_properties) / sizeof(plane_properties[0])))

/* The property with this number, or nothing. */
static const struct drmdrv_property *property_with_id(uint32_t id) {
    if (id == plane_type_property.id)
        return &plane_type_property;
    if (id == dpms_property.id)
        return &dpms_property;
    return NULL;
}

/* What properties an object has, or whether it is an object at all. */
static int object_properties(struct drmdrv *drm, uint32_t type, uint32_t id,
                             const struct drmdrv_property *const **properties,
                             uint32_t *count) {
    *properties = NULL;
    *count = 0;
    if (type == DRM_MODE_OBJECT_ANY) {
        if (id == DRMDRV_PLANE_ID)
            type = DRM_MODE_OBJECT_PLANE;
        else if (id == DRMDRV_CRTC_ID)
            type = DRM_MODE_OBJECT_CRTC;
        else if (id == DRMDRV_CONNECTOR_ID)
            type = DRM_MODE_OBJECT_CONNECTOR;
        else if (id == DRMDRV_ENCODER_ID)
            type = DRM_MODE_OBJECT_ENCODER;
        else
            return AETHER_NOT_FOUND;
    }
    switch (type) {
    case DRM_MODE_OBJECT_PLANE:
        if (!plane_visible(drm) || id != DRMDRV_PLANE_ID)
            return AETHER_NOT_FOUND;
        *properties = plane_properties;
        *count = PLANE_PROPERTY_COUNT;
        return AETHER_OK;
    case DRM_MODE_OBJECT_CRTC:
        return crtc_with_id(drm, id) != NULL ? AETHER_OK : AETHER_NOT_FOUND;
    case DRM_MODE_OBJECT_CONNECTOR:
        if (id != DRMDRV_CONNECTOR_ID)
            return AETHER_NOT_FOUND;
        *properties = connector_properties;
        *count = 1;
        return AETHER_OK;
    case DRM_MODE_OBJECT_ENCODER:
        return id == DRMDRV_ENCODER_ID ? AETHER_OK : AETHER_NOT_FOUND;
    default:
        /* Everything else -- a framebuffer, a blob, a mode, and any object type
         * this device has never heard of -- is not something that has
         * properties here. */
        return AETHER_NOT_FOUND;
    }
}

/* `DRM_IOCTL_MODE_OBJ_GETPROPERTIES`: the properties of one object, as two
 * arrays that go together -- the numbers and the values they are set to. */
static int
answer_object_properties(struct drmdrv *drm,
                         struct drm_mode_obj_get_properties *request) {
    const struct drmdrv_property *const *properties = NULL;
    uint32_t count = 0;
    int result = object_properties(drm, request->obj_type, request->obj_id,
                                   &properties, &count);
    if (result != AETHER_OK)
        return result;
    uint32_t room = request->count_props;
    request->count_props = count;
    for (uint32_t index = 0; index < count && index < room; ++index) {
        const struct drmdrv_property *p = properties[index];
        uint64_t value =
            p->id == DRMDRV_PROPERTY_DPMS_ID ? drm->dpms : p->value;
        if (copy_element(drm, request->props_ptr, index, &p->id,
                         sizeof(p->id)) != AETHER_OK ||
            copy_element(drm, request->prop_values_ptr, index, &value,
                         sizeof(value)) != AETHER_OK)
            return AETHER_FAULT;
    }
    return AETHER_OK;
}

/* Copies a property name into the fixed field a property query carries it in,
 * truncated rather than overrun. */
static void copy_property_name(char *destination, const char *source) {
    uint32_t index = 0;
    for (; index + 1U < DRM_PROP_NAME_LEN && source[index] != '\0'; ++index)
        destination[index] = source[index];
    destination[index] = '\0';
}

/* `DRM_IOCTL_MODE_GETPROPERTY`: what one property is. */
static int answer_property(struct drmdrv *drm,
                           struct drm_mode_get_property *request) {
    const struct drmdrv_property *property = property_with_id(request->prop_id);
    if (property == NULL)
        return AETHER_NOT_FOUND;
    uint32_t room_values = request->count_values;
    uint32_t room_entries = request->count_enum_blobs;
    copy_property_name(request->name, property->name);
    request->flags = property->flags;
    request->count_values = property->entry_count;
    request->count_enum_blobs = property->entry_count;
    for (uint32_t index = 0; index < property->entry_count; ++index) {
        struct drm_mode_property_enum entry = {
            .value = property->entries[index].value};
        if (index < room_values &&
            copy_element(drm, request->values_ptr, index, &entry.value,
                         sizeof(entry.value)) != AETHER_OK)
            return AETHER_FAULT;
        if (index < room_entries && request->enum_blob_ptr) {
            copy_property_name(entry.name, property->entries[index].name);
            if (copy_element(drm, request->enum_blob_ptr, index, &entry,
                             sizeof(entry)) != AETHER_OK)
                return AETHER_FAULT;
        }
    }
    return AETHER_OK;
}

/* Every buffer this device makes is a dumb buffer, so making one is the whole
 * of `CREATE_DUMB`: there is no format yet (a dumb buffer is memory with a
 * shape and no pixel format), and the stride is the server's to choose rather
 * than the caller's, which is why `pitch` comes back rather than being asked
 * for. */
static int make_dumb(struct drmdrv *drm, struct drm_mode_create_dumb *dumb) {
    if (dumb->width == 0 || dumb->height == 0)
        return AETHER_INVALID;
    /* Four bytes a pixel is what `bpp` means here for either format this device
     * has; a caller that asked for something else is asking for a buffer the
     * scanout could not read. */
    if (dumb->bpp != 0 && dumb->bpp != 32)
        return AETHER_NOT_SUPPORTED;
    struct drmdrv_buffer buffer;
    int result =
        drmdrv_buffer_create(drm, dumb->width, dumb->height,
                             AETHER_DISPLAY_FORMAT_XRGB8888, &buffer, NULL);
    if (result != AETHER_OK)
        return result;
    dumb->handle = buffer.handle;
    dumb->pitch = buffer.pitch;
    dumb->size = buffer.size;
    return AETHER_OK;
}

/* `MAP_DUMB` answers with the offset `mmap` is then called with. */
static int map_dumb(struct drmdrv *drm, struct drm_mode_map_dumb *map) {
    return drmdrv_map(drm, map->handle, &map->offset);
}

static int destroy_dumb(struct drmdrv *drm,
                        struct drm_mode_destroy_dumb *dumb) {
    return drmdrv_buffer_destroy(drm, dumb->handle);
}

/* Each framebuffer has an independent name and keeps its GEM buffer alive.
 * This allows KMS users to close imported handles immediately after ADDFB2. */
static int add_framebuffer(struct drmdrv *drm,
                           struct drm_mode_fb_cmd *command) {
    struct drmdrv_buffer *buffer = buffer_with_handle(drm, command->handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    return drmdrv_framebuffer_add(drm, buffer->handle, &command->fb_id);
}

static int add_framebuffer2(struct drmdrv *drm,
                            struct drm_mode_fb_cmd2 *command) {
    if (command->handles[1] != 0 || command->handles[2] != 0 ||
        command->handles[3] != 0)
        return AETHER_NOT_SUPPORTED;
    struct drmdrv_buffer *buffer = buffer_with_handle(drm, command->handles[0]);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    if (command->width == 0 || command->height == 0 ||
        command->pitches[0] != buffer->pitch || command->offsets[0] != 0)
        return AETHER_INVALID;
    if ((command->flags & ~DRM_MODE_FB_MODIFIERS) != 0 ||
        command->modifier[0] != 0)
        return AETHER_NOT_SUPPORTED;
    for (size_t index = 0; index < PLANE_FORMAT_COUNT; ++index) {
        if (plane_formats[index] == command->pixel_format)
            return drmdrv_framebuffer_add_view(drm, buffer->handle,
                                               command->width, command->height,
                                               &command->fb_id);
    }
    return AETHER_NOT_SUPPORTED;
}

/* Framebuffers hold their own buffer references, independent of GEM handles. */
static int remove_framebuffer(struct drmdrv *drm, uint32_t *framebuffer) {
    return drmdrv_framebuffer_remove(drm, *framebuffer);
}

/* A client capability is a setting, not a question: a compositor says which DRM
 * features it wants honoured and the device says whether it can. */
static int set_client_capability(struct drmdrv *drm,
                                 struct drm_set_client_cap *capability) {
    switch (capability->capability) {
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        /* True, and it has to be answered true to be any use: this is the
         * switch that decides whether a client is told about the primary plane
         * at all -- see `plane_visible` -- and it is turned on before anything
         * else is asked that matters. */
        if (capability->value > 1)
            return AETHER_INVALID;
        drm->universal_planes = capability->value != 0;
        return AETHER_OK;
    case DRM_CLIENT_CAP_ATOMIC:
        /* False, and this one is a limitation rather than a setting that
         * happens to be off. */
        drm->atomic = false;
        return AETHER_NOT_SUPPORTED;
    default:
        /* Every other capability is one this device does not have, and the
         * answer is the same as it would be for a number it had never heard of.
         */
        return AETHER_NOT_SUPPORTED;
    }
}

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
        buffer = buffer_with_handle(drm, handle);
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
    const struct drmdrv_buffer *buffer = buffer_with_handle(drm, handle);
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
        buffer = buffer_with_handle(drm, info->bo_handle);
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

/* A GEM handle given back: the same record `MODE_DESTROY_DUMB` releases, found
 * by the handle rather than by the dumb-buffer name. */
static int close_buffer(struct drmdrv *drm, struct drm_gem_close *close) {
    return drmdrv_buffer_destroy(drm, close->handle);
}

int drmdrv_ioctl(struct drmdrv *drm, unsigned long request, void *argument) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;

    /* A request that carries nothing is answered before the argument is looked
     * at, because there is nothing to look at: passing a null pointer for one
     * of these is what a caller does and is not a mistake. */
    switch (request) {
    case DRM_IOCTL_SET_MASTER:
    case DRM_IOCTL_DROP_MASTER:
        /* Master is who is driving the device. */
        return AETHER_OK;
    default:
        break;
    }

    if (argument == NULL)
        return AETHER_INVALID;

    switch (request) {
    case DRM_IOCTL_VERSION:
        return answer_version(drm, (struct drm_version *)argument);
    case DRM_IOCTL_GET_CAP:
        return answer_capability((struct drm_get_cap *)argument);
    case DRM_IOCTL_GET_MAGIC: {
        uint32_t magic = __atomic_load_n(&drm->magic, __ATOMIC_ACQUIRE);
        if (magic == 0) {
            uint32_t candidate;
            do {
                candidate =
                    __atomic_add_fetch(&next_magic, 1U, __ATOMIC_RELAXED);
            } while (candidate == 0);
            uint32_t empty = 0;
            (void)__atomic_compare_exchange_n(&drm->magic, &empty, candidate,
                                              false, __ATOMIC_RELEASE,
                                              __ATOMIC_RELAXED);
            magic = __atomic_load_n(&drm->magic, __ATOMIC_ACQUIRE);
        }
        ((struct drm_auth *)argument)->magic = magic;
        return AETHER_OK;
    }
    case DRM_IOCTL_SET_CLIENT_CAP:
        return set_client_capability(drm,
                                     (struct drm_set_client_cap *)argument);
    case DRM_IOCTL_MODE_GETRESOURCES:
        return answer_resources(drm, (struct drm_mode_card_res *)argument);
    case DRM_IOCTL_MODE_GETCRTC:
        return answer_crtc(drm, (struct drm_mode_crtc *)argument);
    case DRM_IOCTL_MODE_GETGAMMA:
    case DRM_IOCTL_MODE_SETGAMMA: {
        const struct drm_mode_crtc_lut *lut = argument;
        if (crtc_with_id(drm, lut->crtc_id) == NULL)
            return AETHER_NOT_FOUND;
        /* The CRTC advertises an empty ramp. There are no entries to copy. */
        return lut->gamma_size == 0 ? AETHER_OK : AETHER_INVALID;
    }
    case DRM_IOCTL_MODE_CURSOR:
    case DRM_IOCTL_MODE_CURSOR2: {
        const struct drm_mode_cursor *cursor = argument;
        if (cursor->flags == 0 ||
            (cursor->flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE)) != 0)
            return AETHER_INVALID;
        if (crtc_with_id(drm, cursor->crtc_id) == NULL)
            return AETHER_NOT_FOUND;
        /* Legacy KMS disables the cursor even on devices without a cursor
         * plane. */
        if ((cursor->flags & DRM_MODE_CURSOR_BO) != 0 && cursor->handle != 0)
            return AETHER_NOT_SUPPORTED;
        return AETHER_OK;
    }
    case DRM_IOCTL_MODE_SETCRTC: {
        struct drm_mode_crtc *crtc = (struct drm_mode_crtc *)argument;
        struct drmdrv_crtc *state = crtc_with_id(drm, crtc->crtc_id);
        if (state == NULL)
            return AETHER_NOT_FOUND;
        /* A CRTC set without a mode is the one that accompanies a page flip:
         * the mode is not being changed and `mode_valid` is zero. */
        if (crtc->x != 0 || crtc->y != 0)
            return AETHER_NOT_SUPPORTED;
        if (crtc->mode_valid &&
            (crtc->mode.hdisplay != 0 && crtc->mode.vdisplay != 0)) {
            (void)drmdrv_screen(drm, NULL, NULL, NULL, NULL);
        }
        return drmdrv_set_crtc(drm, crtc->crtc_id, crtc->fb_id);
    }
    case DRM_IOCTL_MODE_GETCONNECTOR:
        return answer_connector(drm, (struct drm_mode_get_connector *)argument);
    case DRM_IOCTL_MODE_GETENCODER:
        return answer_encoder(drm, (struct drm_mode_get_encoder *)argument);
    case DRM_IOCTL_MODE_GETPLANE:
        return answer_plane(drm, (struct drm_mode_get_plane *)argument);
    case DRM_IOCTL_MODE_SETPLANE:
        return answer_set_plane(drm, (struct drm_mode_set_plane *)argument);
    case DRM_IOCTL_MODE_GETPLANERESOURCES:
        return answer_plane_resources(
            drm, (struct drm_mode_get_plane_res *)argument);
    case DRM_IOCTL_MODE_OBJ_GETPROPERTIES:
        return answer_object_properties(
            drm, (struct drm_mode_obj_get_properties *)argument);
    case DRM_IOCTL_MODE_GETPROPERTY:
        return answer_property(drm, (struct drm_mode_get_property *)argument);
    case DRM_IOCTL_MODE_OBJ_SETPROPERTY: {
        struct drm_mode_obj_set_property *set =
            (struct drm_mode_obj_set_property *)argument;
        const struct drmdrv_property *const *properties = NULL;
        uint32_t count = 0;
        if (object_properties(drm, set->obj_type, set->obj_id, &properties,
                              &count) != AETHER_OK)
            return AETHER_NOT_FOUND;
        for (uint32_t index = 0; index < count; ++index)
            if (properties[index]->id == set->prop_id) {
                if (set->prop_id == DRMDRV_PROPERTY_DPMS_ID)
                    return set->value <= DRM_MODE_DPMS_OFF
                               ? drmdrv_set_dpms(drm, (uint32_t)set->value)
                               : AETHER_INVALID;
                return AETHER_NOT_SUPPORTED;
            }
        return AETHER_NOT_FOUND;
    }
    case DRM_IOCTL_MODE_SETPROPERTY: {
        struct drm_mode_connector_set_property *set = argument;
        if (set->connector_id != DRMDRV_CONNECTOR_ID ||
            set->prop_id != DRMDRV_PROPERTY_DPMS_ID)
            return AETHER_NOT_FOUND;
        return set->value <= DRM_MODE_DPMS_OFF
                   ? drmdrv_set_dpms(drm, (uint32_t)set->value)
                   : AETHER_INVALID;
    }
    case DRM_IOCTL_MODE_CREATE_DUMB:
        return make_dumb(drm, (struct drm_mode_create_dumb *)argument);
    case DRM_IOCTL_MODE_MAP_DUMB:
        return map_dumb(drm, (struct drm_mode_map_dumb *)argument);
    case DRM_IOCTL_MODE_DESTROY_DUMB:
        return destroy_dumb(drm, (struct drm_mode_destroy_dumb *)argument);
    case DRM_IOCTL_MODE_ADDFB:
        return add_framebuffer(drm, (struct drm_mode_fb_cmd *)argument);
    case DRM_IOCTL_MODE_ADDFB2:
        return add_framebuffer2(drm, (struct drm_mode_fb_cmd2 *)argument);
    case DRM_IOCTL_MODE_RMFB:
        return remove_framebuffer(drm, (uint32_t *)argument);
    case DRM_IOCTL_MODE_PAGE_FLIP: {
        struct drm_mode_crtc_page_flip *flip =
            (struct drm_mode_crtc_page_flip *)argument;
        if ((flip->flags & DRM_MODE_PAGE_FLIP_EVENT) == 0)
            return AETHER_NOT_SUPPORTED;
        return drmdrv_page_flip(drm, flip->crtc_id, flip->fb_id,
                                flip->user_data);
    }
    case DRM_IOCTL_VIRTGPU_GETPARAM: {
        struct drm_virtgpu_getparam *param =
            (struct drm_virtgpu_getparam *)argument;
        /* The caller's number is this protocol's number. */
        uint64_t answer = 0;
        int result = drmdrv_parameter(drm, (uint32_t)param->param, &answer);
        if (result != AETHER_OK)
            return result;
        /* Four bytes and not eight. */
        return copy_element(drm, param->value, 0, &answer, sizeof(int));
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
        /* One renderer is offered and it is named by number, so a caller asking
         * for another one is asking a question this device has no answer to --
         * which the kernel reports the same way it reports an absent renderer,
         * because from the caller's side they are the same thing: the
         * description it named is not there. */
        if (caps->cap_set_id != DRM_VIRTGPU_CAPSET_VIRGL)
            return AETHER_INVALID;
        struct drmdrv_renderer renderer;
        size_t written = 0;
        int result =
            drmdrv_capset(drm, &renderer, (void *)(uintptr_t)caps->addr,
                          caps->size, &written);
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
        if (buffer_with_handle(drm, wait->handle) == NULL)
            return AETHER_NOT_FOUND;
        return AETHER_OK;
    }
    case DRM_IOCTL_GEM_CLOSE:
        return close_buffer(drm, (struct drm_gem_close *)argument);
    case DRM_IOCTL_MODE_DIRTYFB:
        /* Tells a device which part of a framebuffer was drawn into, for
         * hardware that has to be told to fetch it again. */
        return AETHER_OK;
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
