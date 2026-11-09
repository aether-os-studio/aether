#include "console.h"
#include "drm.h"
#include "thread.h"

#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* Mode setting: DRM's objects and atomic state, mapped onto KAPI heads the
 * way nvidia-drm-crtc.c and nvidia-drm-modeset.c do it. */

#define FLIP_TIMEOUT_NS UINT64_C(3000000000)
#define BLOB_MAX (1U << 20)
#define ATOMIC_PROPS_MAX 4096U
#define MODE_PROBE_MAX 4096U

struct format {
    uint32_t fourcc;
    enum NvKmsSurfaceMemoryFormat nvkms;
    uint8_t planes;
};

static const struct format formats[] = {
    {DRM_FOURCC('A', 'R', '1', '5'), NvKmsSurfaceMemoryFormatA1R5G5B5, 1},
    {DRM_FOURCC('X', 'R', '1', '5'), NvKmsSurfaceMemoryFormatX1R5G5B5, 1},
    {DRM_FOURCC('R', 'G', '1', '6'), NvKmsSurfaceMemoryFormatR5G6B5, 1},
    {DRM_FOURCC('A', 'R', '2', '4'), NvKmsSurfaceMemoryFormatA8R8G8B8, 1},
    {DRM_FOURCC('X', 'R', '2', '4'), NvKmsSurfaceMemoryFormatX8R8G8B8, 1},
    {DRM_FOURCC('X', 'B', '2', '4'), NvKmsSurfaceMemoryFormatX8B8G8R8, 1},
    {DRM_FOURCC('A', 'B', '3', '0'), NvKmsSurfaceMemoryFormatA2B10G10R10, 1},
    {DRM_FOURCC('X', 'B', '3', '0'), NvKmsSurfaceMemoryFormatX2B10G10R10, 1},
    {DRM_FOURCC('A', 'B', '2', '4'), NvKmsSurfaceMemoryFormatA8B8G8R8, 1},
    {DRM_FOURCC('A', 'B', '4', '8'), NvKmsSurfaceMemoryFormatR16G16B16A16, 1},
    {DRM_FOURCC('A', 'B', '4', 'H'), NvKmsSurfaceMemoryFormatRF16GF16BF16AF16,
     1},
    {DRM_FOURCC('X', 'B', '4', 'H'), NvKmsSurfaceMemoryFormatRF16GF16BF16XF16,
     1},
    {DRM_FOURCC('Y', 'U', 'Y', 'V'), NvKmsSurfaceMemoryFormatY8_U8__Y8_V8_N422,
     1},
    {DRM_FOURCC('U', 'Y', 'V', 'Y'), NvKmsSurfaceMemoryFormatU8_Y8__V8_Y8_N422,
     1},
    {DRM_FOURCC('N', 'V', '2', '4'), NvKmsSurfaceMemoryFormatY8___V8U8_N444, 2},
    {DRM_FOURCC('N', 'V', '4', '2'), NvKmsSurfaceMemoryFormatY8___U8V8_N444, 2},
    {DRM_FOURCC('N', 'V', '1', '6'), NvKmsSurfaceMemoryFormatY8___V8U8_N422, 2},
    {DRM_FOURCC('N', 'V', '6', '1'), NvKmsSurfaceMemoryFormatY8___U8V8_N422, 2},
    {DRM_FOURCC('N', 'V', '1', '2'), NvKmsSurfaceMemoryFormatY8___V8U8_N420, 2},
    {DRM_FOURCC('N', 'V', '2', '1'), NvKmsSurfaceMemoryFormatY8___U8V8_N420, 2},
    {DRM_FOURCC('P', '2', '1', '0'), NvKmsSurfaceMemoryFormatY10___V10U10_N422,
     2},
    {DRM_FOURCC('P', '0', '1', '0'), NvKmsSurfaceMemoryFormatY10___V10U10_N420,
     2},
    {DRM_FOURCC('P', '0', '1', '2'), NvKmsSurfaceMemoryFormatY12___V12U12_N420,
     2},
};

#define FORMAT_COUNT (sizeof(formats) / sizeof(*formats))

static const struct format *format_of(uint32_t fourcc) {
    for (size_t index = 0; index < FORMAT_COUNT; ++index)
        if (formats[index].fourcc == fourcc)
            return &formats[index];
    return NULL;
}

struct property_info {
    const char *name;
    uint32_t flags;
    uint64_t min, max;
    const char *const *names;
    size_t count;
};

static const char *const plane_types[] = {"Overlay", "Primary", "Cursor"};
static const char *const dpms_names[] = {"On", "Standby", "Suspend", "Off"};
static const char *const link_names[] = {"Good", "Bad"};

static const struct property_info properties[PROP_COUNT] = {
    [PROP_TYPE] = {"type", DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE, 0, 0,
                   plane_types, 3},
    [PROP_FB_ID] = {"FB_ID", DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC,
                    DRM_MODE_OBJECT_FB, 0, NULL, 0},
    [PROP_CRTC_ID] = {"CRTC_ID", DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC,
                      DRM_MODE_OBJECT_CRTC, 0, NULL, 0},
    [PROP_SRC_X] = {"SRC_X", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0,
                    UINT32_MAX, NULL, 0},
    [PROP_SRC_Y] = {"SRC_Y", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0,
                    UINT32_MAX, NULL, 0},
    [PROP_SRC_W] = {"SRC_W", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0,
                    UINT32_MAX, NULL, 0},
    [PROP_SRC_H] = {"SRC_H", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0,
                    UINT32_MAX, NULL, 0},
    [PROP_CRTC_X] = {"CRTC_X",
                     DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC,
                     (uint64_t)(int64_t)INT32_MIN, INT32_MAX, NULL, 0},
    [PROP_CRTC_Y] = {"CRTC_Y",
                     DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC,
                     (uint64_t)(int64_t)INT32_MIN, INT32_MAX, NULL, 0},
    [PROP_CRTC_W] = {"CRTC_W", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0,
                     INT32_MAX, NULL, 0},
    [PROP_CRTC_H] = {"CRTC_H", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0,
                     INT32_MAX, NULL, 0},
    [PROP_IN_FORMATS] = {"IN_FORMATS",
                         DRM_MODE_PROP_BLOB | DRM_MODE_PROP_IMMUTABLE, 0, 0,
                         NULL, 0},
    [PROP_ACTIVE] = {"ACTIVE", DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC, 0, 1,
                     NULL, 0},
    [PROP_MODE_ID] = {"MODE_ID", DRM_MODE_PROP_BLOB | DRM_MODE_PROP_ATOMIC, 0,
                      0, NULL, 0},
    [PROP_VRR_ENABLED] = {"VRR_ENABLED", DRM_MODE_PROP_RANGE, 0, 1, NULL, 0},
    [PROP_DPMS] = {"DPMS", DRM_MODE_PROP_ENUM, 0, 0, dpms_names, 4},
    [PROP_EDID] = {"EDID", DRM_MODE_PROP_BLOB | DRM_MODE_PROP_IMMUTABLE, 0, 0,
                   NULL, 0},
    [PROP_LINK_STATUS] = {"link-status", DRM_MODE_PROP_ENUM, 0, 0, link_names,
                          2},
    [PROP_NON_DESKTOP] = {"non-desktop",
                          DRM_MODE_PROP_RANGE | DRM_MODE_PROP_IMMUTABLE, 0, 1,
                          NULL, 0},
};

static const enum drm_property plane_properties[] = {
    PROP_TYPE,   PROP_FB_ID,  PROP_CRTC_ID, PROP_SRC_X,
    PROP_SRC_Y,  PROP_SRC_W,  PROP_SRC_H,   PROP_CRTC_X,
    PROP_CRTC_Y, PROP_CRTC_W, PROP_CRTC_H,  PROP_IN_FORMATS};
static const enum drm_property crtc_properties[] = {PROP_ACTIVE, PROP_MODE_ID,
                                                    PROP_VRR_ENABLED};
static const enum drm_property connector_properties[] = {
    PROP_CRTC_ID, PROP_DPMS, PROP_EDID, PROP_LINK_STATUS, PROP_NON_DESKTOP};

/* A commit in the making: copies of every state, and what it touches. */
struct state {
    struct drm_plane_state *planes;
    struct drm_crtc_state *crtcs;
    struct drm_connector_state *connectors;
    uint64_t planes_touched;
    uint32_t crtcs_touched;
    uint32_t flags;
    uint64_t user_data;
    struct drm_file *file;
};

/* The display changing hands, and why it did not: the screen shows nothing of
 * it, and the boot log is what is left on it when a takeover fails. */
static void report(enum aether_log_level level, const char *format, ...) {
    char line[160];
    va_list arguments;
    va_start(arguments, format);
    int length = uvsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (length > 0)
        (void)aether_log_print(
            level, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1U);
}

static uint64_t now_ns(void) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    return now > 0 ? (uint64_t)now : 0;
}

/* --- Objects ------------------------------------------------------------ */

static struct drm_crtc *crtc_by_id(uint32_t id, size_t *index) {
    for (size_t at = 0; at < drm_card.crtc_count; ++at) {
        if (drm_card.crtcs[at].id == id) {
            if (index != NULL)
                *index = at;
            return &drm_card.crtcs[at];
        }
    }
    return NULL;
}

static struct drm_plane *plane_by_id(uint32_t id, size_t *index) {
    for (size_t at = 0; at < drm_card.plane_count; ++at) {
        if (drm_card.planes[at].id == id) {
            if (index != NULL)
                *index = at;
            return &drm_card.planes[at];
        }
    }
    return NULL;
}

static struct drm_connector *connector_by_id(uint32_t id, size_t *index) {
    for (size_t at = 0; at < drm_card.connector_count; ++at) {
        if (drm_card.connectors[at].id == id) {
            if (index != NULL)
                *index = at;
            return &drm_card.connectors[at];
        }
    }
    return NULL;
}

static struct drm_encoder *encoder_by_id(uint32_t id) {
    for (size_t at = 0; at < drm_card.encoder_count; ++at)
        if (drm_card.encoders[at].id == id)
            return &drm_card.encoders[at];
    return NULL;
}

/* The encoder a connector drives: the one its last probe found. */
static struct drm_encoder *connector_encoder(const struct drm_connector *c) {
    if (c->detected < c->encoder_count)
        return &drm_card.encoders[c->encoders[c->detected]];
    return c->encoder_count != 0 ? &drm_card.encoders[c->encoders[0]] : NULL;
}

static void mode_from_kapi(const struct NvKmsKapiDisplayMode *in,
                           struct drm_mode_modeinfo *out) {
    const struct NvKmsKapiDisplayModeTimings *t = &in->timings;
    memset(out, 0, sizeof(*out));
    out->clock = (t->pixelClockHz + 500U) / 1000U;
    out->hdisplay = (uint16_t)t->hVisible;
    out->hsync_start = (uint16_t)t->hSyncStart;
    out->hsync_end = (uint16_t)t->hSyncEnd;
    out->htotal = (uint16_t)t->hTotal;
    out->hskew = (uint16_t)t->hSkew;
    out->vdisplay = (uint16_t)t->vVisible;
    out->vsync_start = (uint16_t)t->vSyncStart;
    out->vsync_end = (uint16_t)t->vSyncEnd;
    out->vtotal = (uint16_t)t->vTotal;
    out->vrefresh = (t->refreshRate + 500U) / 1000U;
    out->flags = (t->flags.interlaced ? DRM_MODE_FLAG_INTERLACE : 0) |
                 (t->flags.doubleScan ? DRM_MODE_FLAG_DBLSCAN : 0) |
                 (t->flags.hSyncPos ? DRM_MODE_FLAG_PHSYNC : 0) |
                 (t->flags.hSyncNeg ? DRM_MODE_FLAG_NHSYNC : 0) |
                 (t->flags.vSyncPos ? DRM_MODE_FLAG_PVSYNC : 0) |
                 (t->flags.vSyncNeg ? DRM_MODE_FLAG_NVSYNC : 0);
    out->type = DRM_MODE_TYPE_DRIVER;
    if (in->name[0] != '\0') {
        memcpy(out->name, in->name, sizeof(out->name) - 1U);
        return;
    }
    /* drm_mode_set_name: "<width>x<height>" and an "i" when interlaced. */
    char *at = out->name;
    uint32_t values[] = {t->hVisible, t->vVisible};
    for (size_t value = 0; value < 2; ++value) {
        char digits[10];
        size_t length = 0;
        uint32_t left = values[value];
        do {
            digits[length++] = (char)('0' + left % 10U);
            left /= 10U;
        } while (left != 0 && length < sizeof(digits));
        while (length != 0)
            *at++ = digits[--length];
        if (value == 0)
            *at++ = 'x';
    }
    if (t->flags.interlaced)
        *at = 'i';
}

static void mode_to_kapi(const struct drm_mode_modeinfo *in,
                         struct NvKmsKapiDisplayMode *out) {
    memset(out, 0, sizeof(*out));
    struct NvKmsKapiDisplayModeTimings *t = &out->timings;
    uint32_t refresh = in->vrefresh;
    if (refresh == 0 && in->htotal != 0 && in->vtotal != 0) {
        uint64_t pixels = (uint64_t)in->htotal * in->vtotal;
        refresh =
            (uint32_t)(((uint64_t)in->clock * 1000U + pixels / 2U) / pixels);
        if ((in->flags & DRM_MODE_FLAG_INTERLACE) != 0)
            refresh *= 2U;
        if ((in->flags & DRM_MODE_FLAG_DBLSCAN) != 0)
            refresh /= 2U;
    }
    t->refreshRate = refresh * 1000U;
    t->pixelClockHz = in->clock * 1000U;
    t->hVisible = in->hdisplay;
    t->hSyncStart = in->hsync_start;
    t->hSyncEnd = in->hsync_end;
    t->hTotal = in->htotal;
    t->hSkew = in->hskew;
    t->vVisible = in->vdisplay;
    t->vSyncStart = in->vsync_start;
    t->vSyncEnd = in->vsync_end;
    t->vTotal = in->vtotal;
    t->flags.interlaced = (in->flags & DRM_MODE_FLAG_INTERLACE) != 0;
    t->flags.doubleScan = (in->flags & DRM_MODE_FLAG_DBLSCAN) != 0;
    t->flags.hSyncPos = (in->flags & DRM_MODE_FLAG_PHSYNC) != 0;
    t->flags.hSyncNeg = (in->flags & DRM_MODE_FLAG_NHSYNC) != 0;
    t->flags.vSyncPos = (in->flags & DRM_MODE_FLAG_PVSYNC) != 0;
    t->flags.vSyncNeg = (in->flags & DRM_MODE_FLAG_NVSYNC) != 0;
    memcpy(out->name, in->name, sizeof(out->name) - 1U);
}

/* Refresh what a connector reports: status, EDID and modes. */
static void probe(struct drm_connector *connector) {
    struct NvKmsKapiDynamicDisplayParams *params = ucalloc(1, sizeof(*params));
    if (params == NULL)
        return;
    struct drm_mode_modeinfo *modes = NULL;
    size_t count = 0;
    bool connected = false;
    for (size_t at = 0; at < connector->encoder_count && !connected; ++at) {
        struct drm_encoder *encoder =
            &drm_card.encoders[connector->encoders[at]];
        memset(params, 0, sizeof(*params));
        params->handle = encoder->display;
        if (!drm_card.kms->getDynamicDisplayInfo(drm_card.device, params) ||
            !params->connected)
            continue;
        connected = true;
        connector->detected = at;
        for (NvU32 index = 0; index < MODE_PROBE_MAX; ++index) {
            struct NvKmsKapiDisplayMode mode;
            NvBool valid = NV_FALSE, preferred = NV_FALSE;
            int found =
                drm_card.kms->getDisplayMode(drm_card.device, encoder->display,
                                             index, &mode, &valid, &preferred);
            if (found <= 0)
                break;
            if (!valid)
                continue;
            struct drm_mode_modeinfo *grown =
                urealloc(modes, (count + 1U) * sizeof(*modes));
            if (grown == NULL)
                break;
            modes = grown;
            mode_from_kapi(&mode, &modes[count]);
            if (preferred)
                modes[count].type |= DRM_MODE_TYPE_PREFERRED;
            if (count == 0) {
                connector->width_mm = mode.timings.widthMM;
                connector->height_mm = mode.timings.heightMM;
            }
            ++count;
        }
        drm_blob_put(connector->edid);
        connector->edid = params->edid.bufferSize != 0
                              ? drm_blob_create(NULL, params->edid.buffer,
                                                params->edid.bufferSize)
                              : NULL;
    }
    if (!connected) {
        drm_blob_put(connector->edid);
        connector->edid = NULL;
        connector->detected = SIZE_MAX;
    }
    connector->status = connected ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED;
    ufree(connector->modes);
    connector->modes = modes;
    connector->mode_count = count;
    ufree(params);
}

static uint32_t encoder_type(NvKmsConnectorSignalFormat signal) {
    switch (signal) {
    case NVKMS_CONNECTOR_SIGNAL_FORMAT_TMDS:
    case NVKMS_CONNECTOR_SIGNAL_FORMAT_DP:
        return DRM_MODE_ENCODER_TMDS;
    case NVKMS_CONNECTOR_SIGNAL_FORMAT_LVDS:
        return DRM_MODE_ENCODER_LVDS;
    case NVKMS_CONNECTOR_SIGNAL_FORMAT_VGA:
        return DRM_MODE_ENCODER_DAC;
    case NVKMS_CONNECTOR_SIGNAL_FORMAT_DSI:
        return DRM_MODE_ENCODER_DSI;
    default:
        return DRM_MODE_ENCODER_NONE;
    }
}

static uint32_t connector_type(NvKmsConnectorType type, bool internal) {
    switch (type) {
    case NVKMS_CONNECTOR_TYPE_DP:
        return internal ? DRM_MODE_CONNECTOR_eDP
                        : DRM_MODE_CONNECTOR_DisplayPort;
    case NVKMS_CONNECTOR_TYPE_HDMI:
        return DRM_MODE_CONNECTOR_HDMIA;
    case NVKMS_CONNECTOR_TYPE_DVI_D:
        return DRM_MODE_CONNECTOR_DVID;
    case NVKMS_CONNECTOR_TYPE_DVI_I:
        return DRM_MODE_CONNECTOR_DVII;
    case NVKMS_CONNECTOR_TYPE_LVDS:
        return DRM_MODE_CONNECTOR_LVDS;
    case NVKMS_CONNECTOR_TYPE_VGA:
        return DRM_MODE_CONNECTOR_VGA;
    case NVKMS_CONNECTOR_TYPE_DSI:
        return DRM_MODE_CONNECTOR_DSI;
    case NVKMS_CONNECTOR_TYPE_DP_SERIALIZER:
        return DRM_MODE_CONNECTOR_DisplayPort;
    default:
        return DRM_MODE_CONNECTOR_Unknown;
    }
}

/* IN_FORMATS: every format with each modifier, cursors linear only. */
static struct drm_blob *in_formats(const struct drm_plane *plane) {
    size_t modifiers =
        plane->type == DRM_PLANE_TYPE_CURSOR ? 1U : drm_card.modifier_count;
    size_t formats_size = plane->format_count * sizeof(uint32_t);
    size_t formats_offset = sizeof(struct drm_format_modifier_blob);
    size_t modifiers_offset =
        (formats_offset + formats_size + 7U) & ~(size_t)7U;
    size_t size =
        modifiers_offset + modifiers * sizeof(struct drm_format_modifier);
    uint8_t *data = ucalloc(1, size);
    if (data == NULL)
        return NULL;
    struct drm_format_modifier_blob header = {
        .version = FORMAT_BLOB_CURRENT,
        .count_formats = (uint32_t)plane->format_count,
        .formats_offset = (uint32_t)formats_offset,
        .count_modifiers = (uint32_t)modifiers,
        .modifiers_offset = (uint32_t)modifiers_offset};
    memcpy(data, &header, sizeof(header));
    memcpy(data + formats_offset, plane->formats, formats_size);
    uint64_t mask = plane->format_count >= 64U
                        ? UINT64_MAX
                        : (UINT64_C(1) << plane->format_count) - 1U;
    for (size_t at = 0; at < modifiers; ++at) {
        struct drm_format_modifier entry = {
            .formats = mask,
            .modifier = plane->type == DRM_PLANE_TYPE_CURSOR
                            ? DRM_FORMAT_MOD_LINEAR
                            : drm_card.modifiers[at]};
        memcpy(data + modifiers_offset + at * sizeof(entry), &entry,
               sizeof(entry));
    }
    struct drm_blob *blob = drm_blob_create(NULL, data, size);
    ufree(data);
    return blob;
}

static int plane_add(uint32_t head, uint32_t layer, uint32_t type) {
    const struct NvKmsKapiDeviceResourcesInfo *info = &drm_card.info;
    uint32_t modes = type == DRM_PLANE_TYPE_CURSOR
                         ? info->caps.validCursorCompositionModes
                         : info->caps.layer[layer].validCompositionModes;
    NvU64 supported = type == DRM_PLANE_TYPE_CURSOR
                          ? info->caps.supportedCursorSurfaceMemoryFormats
                          : info->supportedSurfaceMemoryFormats[layer];
    struct drm_plane plane = {.type = type, .head = head, .layer = layer};
    if (type == DRM_PLANE_TYPE_PRIMARY &&
        (modes & NVBIT(NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE)) != 0)
        plane.blending = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
    else if ((modes & NVBIT(NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA)) !=
             0)
        plane.blending = NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA;
    else
        return type == DRM_PLANE_TYPE_OVERLAY ? AETHER_OK
                                              : AETHER_NOT_SUPPORTED;
    plane.formats = ucalloc(FORMAT_COUNT, sizeof(uint32_t));
    if (plane.formats == NULL)
        return AETHER_NO_MEMORY;
    for (size_t at = 0; at < FORMAT_COUNT; ++at)
        if ((supported & NVBIT64(formats[at].nvkms)) != 0)
            plane.formats[plane.format_count++] = formats[at].fourcc;
    struct drm_plane *grown =
        urealloc(drm_card.planes, (drm_card.plane_count + 1U) * sizeof(*grown));
    if (grown == NULL) {
        ufree(plane.formats);
        return AETHER_NO_MEMORY;
    }
    drm_card.planes = grown;
    plane.id = drm_allocate_id();
    plane.in_formats = in_formats(&plane);
    drm_card.planes[drm_card.plane_count++] = plane;
    struct drm_crtc *crtc = &drm_card.crtcs[head];
    if (type == DRM_PLANE_TYPE_PRIMARY)
        crtc->primary = drm_card.plane_count - 1U;
    else if (type == DRM_PLANE_TYPE_CURSOR)
        crtc->cursor = drm_card.plane_count - 1U;
    return AETHER_OK;
}

static int connectors_init(void) {
    const struct NvKmsKapiDeviceResourcesInfo *info = &drm_card.info;
    drm_card.connectors =
        ucalloc(info->numConnectors + 1U, sizeof(*drm_card.connectors));
    if (drm_card.connectors == NULL)
        return AETHER_NO_MEMORY;
    uint32_t type_ids[32] = {0};
    for (NvU32 at = 0; at < info->numConnectors; ++at) {
        struct NvKmsKapiConnectorInfo connector;
        if (!drm_card.kms->getConnectorInfo(
                drm_card.device, info->connectorHandles[at], &connector))
            continue;
        struct drm_connector *out =
            &drm_card.connectors[drm_card.connector_count++];
        out->id = drm_allocate_id();
        out->handle = connector.handle;
        out->type = connector_type(connector.type, false);
        out->type_id = ++type_ids[out->type % 32U];
        out->status = DRM_MODE_UNKNOWNCONNECTION;
        out->detected = SIZE_MAX;
        out->state.dpms = DRM_MODE_DPMS_OFF;
    }
    NvU32 count = 0;
    if (!drm_card.kms->getDisplays(drm_card.device, &count, NULL))
        return AETHER_FAULT;
    NvKmsKapiDisplay *displays = ucalloc(count + 1U, sizeof(*displays));
    if (displays == NULL)
        return AETHER_NO_MEMORY;
    if (!drm_card.kms->getDisplays(drm_card.device, &count, displays)) {
        ufree(displays);
        return AETHER_FAULT;
    }
    drm_card.encoders = ucalloc(count + 1U, sizeof(*drm_card.encoders));
    int result = drm_card.encoders != NULL ? AETHER_OK : AETHER_NO_MEMORY;
    for (NvU32 at = 0; at < count && result == AETHER_OK; ++at) {
        struct NvKmsKapiStaticDisplayInfo display;
        if (!drm_card.kms->getStaticDisplayInfo(drm_card.device, displays[at],
                                                &display))
            continue;
        size_t index = 0;
        struct drm_connector *connector = NULL;
        for (; index < drm_card.connector_count; ++index)
            if (drm_card.connectors[index].handle == display.connectorHandle) {
                connector = &drm_card.connectors[index];
                break;
            }
        if (connector == NULL)
            continue;
        struct NvKmsKapiConnectorInfo info_of;
        NvKmsConnectorSignalFormat signal =
            NVKMS_CONNECTOR_SIGNAL_FORMAT_UNKNOWN;
        if (drm_card.kms->getConnectorInfo(drm_card.device, connector->handle,
                                           &info_of)) {
            signal = info_of.signalFormat;
            if (display.internal)
                connector->type = connector_type(info_of.type, true);
        }
        size_t *grown =
            urealloc(connector->encoders,
                     (connector->encoder_count + 1U) * sizeof(*grown));
        if (grown == NULL) {
            result = AETHER_NO_MEMORY;
            break;
        }
        connector->encoders = grown;
        connector->encoders[connector->encoder_count++] =
            drm_card.encoder_count;
        struct drm_encoder *encoder =
            &drm_card.encoders[drm_card.encoder_count++];
        encoder->id = drm_allocate_id();
        encoder->type = encoder_type(signal);
        encoder->possible_crtcs =
            display.headMask & ((1U << drm_card.crtc_count) - 1U);
        encoder->display = displays[at];
        encoder->connector = index;
    }
    ufree(displays);
    for (size_t at = 0; at < drm_card.connector_count; ++at)
        probe(&drm_card.connectors[at]);
    return result;
}

int drm_kms_init(void) {
    const struct NvKmsKapiDeviceResourcesInfo *info = &drm_card.info;
    uint32_t generation = info->caps.genericPageKind == 0x06 ? 2U : 0U;
    drm_card.modifiers = ucalloc(8, sizeof(*drm_card.modifiers));
    if (drm_card.modifiers == NULL)
        return AETHER_NO_MEMORY;
    for (uint32_t height = 0; height <= 5; ++height)
        drm_card.modifiers[drm_card.modifier_count++] =
            DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(
                0, 1, generation, info->caps.genericPageKind, 5U - height);
    drm_card.modifiers[drm_card.modifier_count++] = DRM_FORMAT_MOD_LINEAR;
    uint32_t heads = info->numHeads < NVKMS_KAPI_MAX_HEADS
                         ? info->numHeads
                         : NVKMS_KAPI_MAX_HEADS;
    drm_card.crtcs = ucalloc(heads + 1U, sizeof(*drm_card.crtcs));
    if (drm_card.crtcs == NULL)
        return AETHER_NO_MEMORY;
    for (uint32_t head = 0; head < heads; ++head) {
        struct drm_crtc *crtc = &drm_card.crtcs[drm_card.crtc_count++];
        crtc->id = drm_allocate_id();
        crtc->head = head;
        crtc->primary = crtc->cursor = SIZE_MAX;
        /* As nvidia-drm: a zero scale multiplies every pixel out to black. */
        crtc->applied.modeSetConfig.olutFpNormScale =
            NVKMS_OLUT_FP_NORM_SCALE_DEFAULT;
        for (size_t layer = 0; layer < NVKMS_KAPI_LAYER_MAX; ++layer)
            crtc->applied.layerRequestedConfig[layer].config.csc =
                NVKMS_IDENTITY_CSC_MATRIX;
    }
    for (uint32_t head = 0; head < heads; ++head) {
        int result = plane_add(head, NVKMS_KAPI_LAYER_PRIMARY_IDX,
                               DRM_PLANE_TYPE_PRIMARY);
        uint32_t layers = info->numLayers[head] < NVKMS_KAPI_LAYER_MAX
                              ? info->numLayers[head]
                              : NVKMS_KAPI_LAYER_MAX;
        for (uint32_t layer = 1; layer < layers && result == AETHER_OK; ++layer)
            result = plane_add(head, layer, DRM_PLANE_TYPE_OVERLAY);
        if (result == AETHER_OK && info->caps.maxCursorSizeInPixels != 0)
            result = plane_add(head, NVKMS_KAPI_LAYER_INVALID_IDX,
                               DRM_PLANE_TYPE_CURSOR);
        if (result != AETHER_OK)
            return result;
    }
    return connectors_init();
}

/* --- Flips, vblanks and events ------------------------------------------ */

static void send_flip_event(struct drm_crtc *crtc, struct drm_flip *flip) {
    if (!flip->event || flip->file == NULL)
        return;
    uint64_t ns = now_ns();
    struct drm_event_vblank event = {
        .base = {.type = DRM_EVENT_FLIP_COMPLETE, .length = sizeof(event)},
        .user_data = flip->user_data,
        .tv_sec = (uint32_t)(ns / UINT64_C(1000000000)),
        .tv_usec = (uint32_t)(ns % UINT64_C(1000000000) / 1000U),
        .sequence = (uint32_t)crtc->vblank_count,
        .crtc_id = crtc->id};
    drm_queue_event(flip->file, &event, sizeof(event));
}

/* One flip landed on the head: finish the oldest queued commit. */
static void flip_done(struct drm_crtc *crtc) {
    struct drm_flip *flip = crtc->flips;
    if (flip == NULL)
        return;
    crtc->flips = flip->next;
    send_flip_event(crtc, flip);
    while (flip->deferred != NULL) {
        struct drm_flip *deferred = flip->deferred;
        flip->deferred = deferred->deferred;
        send_flip_event(crtc, deferred);
        ufree(deferred);
    }
    ufree(flip);
    atomic_fetch_add(&drm_card.flip_sequence, 1U);
    nvidia_wake(&drm_card.flip_sequence);
}

static void sequence_event(struct drm_crtc *crtc, struct drm_sequence *s) {
    uint64_t ns = crtc->vblank_ns;
    if (s->type == DRM_EVENT_CRTC_SEQUENCE) {
        struct drm_event_crtc_sequence event = {
            .base = {.type = DRM_EVENT_CRTC_SEQUENCE, .length = sizeof(event)},
            .user_data = s->user_data,
            .time_ns = (int64_t)ns,
            .sequence = crtc->vblank_count};
        drm_queue_event(s->file, &event, sizeof(event));
        return;
    }
    struct drm_event_vblank event = {
        .base = {.type = DRM_EVENT_VBLANK, .length = sizeof(event)},
        .user_data = s->user_data,
        .tv_sec = (uint32_t)(ns / UINT64_C(1000000000)),
        .tv_usec = (uint32_t)(ns % UINT64_C(1000000000) / 1000U),
        .sequence = (uint32_t)crtc->vblank_count,
        .crtc_id = crtc->id};
    drm_queue_event(s->file, &event, sizeof(event));
}

static void vblank_callback(NvU64 data, NvU64 timestamp) {
    (void)timestamp;
    struct drm_crtc *crtc = (struct drm_crtc *)(uintptr_t)data;
    ulock_lock(&drm_card.events);
    ++crtc->vblank_count;
    crtc->vblank_ns = now_ns();
    for (struct drm_sequence **link = &crtc->sequences; *link != NULL;) {
        struct drm_sequence *s = *link;
        if (s->target <= crtc->vblank_count) {
            *link = s->next;
            sequence_event(crtc, s);
            ufree(s);
        } else {
            link = &s->next;
        }
    }
    ulock_unlock(&drm_card.events);
    atomic_fetch_add(&drm_card.flip_sequence, 1U);
    nvidia_wake(&drm_card.flip_sequence);
}

/* Vblank interrupts follow ACTIVE, as drm_crtc_vblank_on/off do. */
static void vblank_follow(struct drm_crtc *crtc) {
    if (crtc->state.active && crtc->vblank_callback == NULL) {
        crtc->vblank_callback = drm_card.kms->registerVblankIntrCallback(
            drm_card.device, crtc->head, vblank_callback,
            (NvU64)(uintptr_t)crtc);
    } else if (!crtc->state.active && crtc->vblank_callback != NULL) {
        drm_card.kms->unregisterVblankIntrCallback(drm_card.device, crtc->head,
                                                   crtc->vblank_callback);
        crtc->vblank_callback = NULL;
        ulock_lock(&drm_card.events);
        while (crtc->sequences != NULL) {
            struct drm_sequence *s = crtc->sequences;
            crtc->sequences = s->next;
            sequence_event(crtc, s);
            ufree(s);
        }
        ulock_unlock(&drm_card.events);
    }
}

void drm_kms_event(const struct NvKmsKapiEvent *event) {
    /* Never the card lock here: a commit holds it while it waits on flips. */
    if (event->type != NVKMS_EVENT_TYPE_FLIP_OCCURRED)
        return;
    ulock_lock(&drm_card.events);
    for (size_t at = 0; at < drm_card.crtc_count; ++at)
        if (drm_card.crtcs[at].head == event->u.flipOccurred.head)
            flip_done(&drm_card.crtcs[at]);
    ulock_unlock(&drm_card.events);
}

/* Wait with the card unlocked until `done` holds or the deadline passes. */
static bool wait_for(bool (*done)(void *), void *argument, uint64_t deadline) {
    ulock_unlock(&drm_card.lock);
    bool result = false;
    for (;;) {
        unsigned int seen = atomic_load(&drm_card.flip_sequence);
        ulock_lock(&drm_card.events);
        result = done(argument);
        ulock_unlock(&drm_card.events);
        if (result || now_ns() >= deadline)
            break;
        nvidia_wait(&drm_card.flip_sequence, seen, deadline);
    }
    ulock_lock(&drm_card.lock);
    return result;
}

static bool flips_idle(void *argument) {
    return ((struct drm_crtc *)argument)->flips == NULL;
}

static void forget_file_objects(struct drm_file *file);

void drm_kms_file_closed(struct drm_file *file) {
    forget_file_objects(file);
    ulock_lock(&drm_card.events);
    for (size_t at = 0; at < drm_card.crtc_count; ++at) {
        struct drm_crtc *crtc = &drm_card.crtcs[at];
        for (struct drm_flip *flip = crtc->flips; flip != NULL;
             flip = flip->next) {
            if (flip->file == file)
                flip->file = NULL;
            for (struct drm_flip *d = flip->deferred; d != NULL;
                 d = d->deferred)
                if (d->file == file)
                    d->file = NULL;
        }
        for (struct drm_sequence **link = &crtc->sequences; *link != NULL;) {
            struct drm_sequence *s = *link;
            if (s->file == file) {
                *link = s->next;
                ufree(s);
            } else {
                link = &s->next;
            }
        }
    }
    ulock_unlock(&drm_card.events);
}

/* --- Atomic state ------------------------------------------------------- */

static void state_free(struct state *state) {
    ufree(state->planes);
    ufree(state->crtcs);
    ufree(state->connectors);
}

static int state_begin(struct state *state, struct drm_file *file) {
    memset(state, 0, sizeof(*state));
    state->file = file;
    state->planes = ucalloc(drm_card.plane_count + 1U, sizeof(*state->planes));
    state->crtcs = ucalloc(drm_card.crtc_count + 1U, sizeof(*state->crtcs));
    state->connectors =
        ucalloc(drm_card.connector_count + 1U, sizeof(*state->connectors));
    if (state->planes == NULL || state->crtcs == NULL ||
        state->connectors == NULL) {
        state_free(state);
        return -E_NOMEM;
    }
    for (size_t at = 0; at < drm_card.plane_count; ++at)
        state->planes[at] = drm_card.planes[at].state;
    for (size_t at = 0; at < drm_card.crtc_count; ++at)
        state->crtcs[at] = drm_card.crtcs[at].state;
    for (size_t at = 0; at < drm_card.connector_count; ++at)
        state->connectors[at] = drm_card.connectors[at].state;
    return 0;
}

static void touch_crtc(struct state *state, uint32_t crtc) {
    if (crtc != 0)
        state->crtcs_touched |= 1U << (crtc - 1U);
}

static void touch_plane(struct state *state, size_t index) {
    state->planes_touched |= UINT64_C(1) << index;
    touch_crtc(state, drm_card.planes[index].state.crtc);
    touch_crtc(state, state->planes[index].crtc);
}

static int crtc_value(uint64_t value, uint32_t *out) {
    if (value == 0) {
        *out = 0;
        return 0;
    }
    size_t index = 0;
    if (value > UINT32_MAX || crtc_by_id((uint32_t)value, &index) == NULL)
        return -E_NOENT;
    *out = (uint32_t)index + 1U;
    return 0;
}

static int set_plane_property(struct state *state, size_t index,
                              enum drm_property property, uint64_t value) {
    struct drm_plane_state *plane = &state->planes[index];
    switch (property) {
    case PROP_FB_ID:
        if (value == 0) {
            plane->fb = NULL;
        } else {
            plane->fb =
                value <= UINT32_MAX ? uhashmap_get(&drm_card.fbs, value) : NULL;
            if (plane->fb == NULL)
                return -E_NOENT;
        }
        break;
    case PROP_CRTC_ID: {
        uint32_t crtc = 0;
        int result = crtc_value(value, &crtc);
        if (result != 0)
            return result;
        if (crtc != 0 &&
            drm_card.crtcs[crtc - 1U].head != drm_card.planes[index].head)
            return -E_INVAL;
        plane->crtc = crtc;
        break;
    }
    case PROP_SRC_X:
    case PROP_SRC_Y:
    case PROP_SRC_W:
    case PROP_SRC_H:
        if (value > UINT32_MAX)
            return -E_INVAL;
        (&plane->src_x)[property - PROP_SRC_X] = (uint32_t)value;
        break;
    case PROP_CRTC_X:
    case PROP_CRTC_Y:
        if ((int64_t)value < INT32_MIN || (int64_t)value > INT32_MAX)
            return -E_INVAL;
        *(property == PROP_CRTC_X ? &plane->crtc_x : &plane->crtc_y) =
            (int32_t)(int64_t)value;
        break;
    case PROP_CRTC_W:
    case PROP_CRTC_H:
        if (value > INT32_MAX)
            return -E_INVAL;
        *(property == PROP_CRTC_W ? &plane->crtc_w : &plane->crtc_h) =
            (uint32_t)value;
        break;
    default:
        return -E_INVAL;
    }
    touch_plane(state, index);
    return 0;
}

static int set_crtc_property(struct state *state, size_t index,
                             enum drm_property property, uint64_t value) {
    struct drm_crtc_state *crtc = &state->crtcs[index];
    switch (property) {
    case PROP_ACTIVE:
        if (value > 1)
            return -E_INVAL;
        crtc->active = value != 0;
        break;
    case PROP_MODE_ID:
        if (value == 0) {
            crtc->mode = NULL;
        } else {
            struct drm_blob *blob = value <= UINT32_MAX
                                        ? uhashmap_get(&drm_card.blobs, value)
                                        : NULL;
            if (blob == NULL)
                return -E_NOENT;
            if (blob->length != sizeof(struct drm_mode_modeinfo))
                return -E_INVAL;
            crtc->mode = blob;
        }
        break;
    case PROP_VRR_ENABLED:
        if (value > 1)
            return -E_INVAL;
        crtc->vrr = value != 0;
        break;
    default:
        return -E_INVAL;
    }
    touch_crtc(state, (uint32_t)index + 1U);
    return 0;
}

static int set_connector_property(struct state *state, size_t index,
                                  enum drm_property property, uint64_t value) {
    struct drm_connector_state *connector = &state->connectors[index];
    switch (property) {
    case PROP_CRTC_ID: {
        uint32_t crtc = 0;
        int result = crtc_value(value, &crtc);
        if (result != 0)
            return result;
        if (crtc != 0) {
            struct drm_encoder *encoder =
                connector_encoder(&drm_card.connectors[index]);
            if (encoder == NULL ||
                (encoder->possible_crtcs & (1U << (crtc - 1U))) == 0)
                return -E_INVAL;
        }
        touch_crtc(state, connector->crtc);
        connector->crtc = crtc;
        touch_crtc(state, crtc);
        return 0;
    }
    case PROP_LINK_STATUS:
        return value == DRM_MODE_LINK_STATUS_GOOD ? 0 : -E_INVAL;
    default:
        return -E_INVAL;
    }
}

static int set_property(struct state *state, uint32_t object,
                        uint32_t property_id, uint64_t value) {
    if (property_id == 0 || property_id > PROP_COUNT)
        return -E_NOENT;
    enum drm_property property = (enum drm_property)(property_id - 1U);
    size_t index = 0;
    if (plane_by_id(object, &index) != NULL)
        return set_plane_property(state, index, property, value);
    if (crtc_by_id(object, &index) != NULL)
        return set_crtc_property(state, index, property, value);
    if (connector_by_id(object, &index) != NULL)
        return set_connector_property(state, index, property, value);
    return -E_NOENT;
}

/* --- Translating state to KAPI ------------------------------------------ */

static void layer_disable(struct NvKmsKapiLayerRequestedConfig *request) {
    memset(request, 0, sizeof(*request));
    request->config.csc = NVKMS_IDENTITY_CSC_MATRIX;
    request->flags.surfaceChanged = NV_TRUE;
    request->flags.srcXYChanged = NV_TRUE;
    request->flags.srcWHChanged = NV_TRUE;
    request->flags.dstXYChanged = NV_TRUE;
    request->flags.dstWHChanged = NV_TRUE;
    request->flags.cscChanged = NV_TRUE;
    request->flags.inputTfChanged = NV_TRUE;
    request->flags.outputTfChanged = NV_TRUE;
    request->flags.inputColorSpaceChanged = NV_TRUE;
    request->flags.inputColorRangeChanged = NV_TRUE;
    request->flags.hdrMetadataChanged = NV_TRUE;
    request->flags.matrixOverridesChanged = NV_TRUE;
    request->flags.ilutChanged = NV_TRUE;
    request->flags.tmoChanged = NV_TRUE;
    request->flags.precompColorPassthroughChanged = NV_TRUE;
}

static int layer_update(const struct drm_plane *plane,
                        const struct drm_plane_state *state, bool async,
                        struct NvKmsKapiLayerRequestedConfig *request) {
    struct NvKmsKapiLayerConfig old = request->config;
    if (state->fb == NULL) {
        layer_disable(request);
        return 0;
    }
    if (state->fb->surface == NULL)
        return -E_INVAL;
    memset(request, 0, sizeof(*request));
    struct NvKmsKapiLayerConfig *config = &request->config;
    config->surface = state->fb->surface;
    config->srcX = (NvU16)(state->src_x >> 16);
    config->srcY = (NvU16)(state->src_y >> 16);
    config->srcWidth = (NvU16)(state->src_w >> 16);
    config->srcHeight = (NvU16)(state->src_h >> 16);
    config->dstX = (NvS16)state->crtc_x;
    config->dstY = (NvS16)state->crtc_y;
    config->dstWidth = (NvU16)state->crtc_w;
    config->dstHeight = (NvU16)state->crtc_h;
    config->csc = old.csc;
    config->compParams.compMode = plane->blending;
    config->minPresentInterval = async ? 0 : 1;
    config->tearing = async;
    /* Always a flip, so a client flipping to the same surface gets its event.
     */
    request->flags.surfaceChanged = NV_TRUE;
    if (old.surface == NULL) {
        request->flags.srcXYChanged = NV_TRUE;
        request->flags.srcWHChanged = NV_TRUE;
        request->flags.dstXYChanged = NV_TRUE;
        request->flags.dstWHChanged = NV_TRUE;
        return 0;
    }
    request->flags.srcXYChanged =
        old.srcX != config->srcX || old.srcY != config->srcY;
    request->flags.srcWHChanged =
        old.srcWidth != config->srcWidth || old.srcHeight != config->srcHeight;
    request->flags.dstXYChanged =
        old.dstX != config->dstX || old.dstY != config->dstY;
    request->flags.dstWHChanged =
        old.dstWidth != config->dstWidth || old.dstHeight != config->dstHeight;
    return 0;
}

static int cursor_update(const struct drm_plane *plane,
                         const struct drm_plane_state *state,
                         struct NvKmsKapiCursorRequestedConfig *request) {
    struct NvKmsKapiCursorRequestedConfig old = *request;
    memset(request, 0, sizeof(*request));
    request->flags.surfaceChanged = NV_TRUE;
    if (state->fb == NULL) {
        request->flags.dstXYChanged = NV_TRUE;
        return 0;
    }
    if (state->fb->surface == NULL)
        return -E_INVAL;
    request->surface = state->fb->surface;
    request->compParams.compMode = plane->blending;
    request->dstX = (NvS16)state->crtc_x;
    request->dstY = (NvS16)state->crtc_y;
    request->flags.dstXYChanged = old.surface == NULL ||
                                  old.dstX != request->dstX ||
                                  old.dstY != request->dstY;
    return 0;
}

static int plane_check(const struct drm_plane *plane,
                       const struct drm_plane_state *state,
                       const struct state *all) {
    if ((state->fb == NULL) != (state->crtc == 0))
        return -E_INVAL;
    if (state->fb == NULL)
        return 0;
    if (all->crtcs[state->crtc - 1U].mode == NULL)
        return -E_INVAL;
    const struct drm_fb *fb = state->fb;
    uint64_t width = (uint64_t)fb->width << 16,
             height = (uint64_t)fb->height << 16;
    if (state->src_w > width || state->src_x > width - state->src_w ||
        state->src_h > height || state->src_y > height - state->src_h ||
        state->crtc_w == 0 || state->crtc_h == 0)
        return -E_RANGE;
    if (plane->type == DRM_PLANE_TYPE_CURSOR &&
        ((state->src_w >> 16) != state->crtc_w ||
         (state->src_h >> 16) != state->crtc_h ||
         state->crtc_w > drm_card.info.caps.maxCursorSizeInPixels ||
         state->crtc_w != state->crtc_h))
        return -E_INVAL;
    return 0;
}

static bool modes_equal(const struct NvKmsKapiDisplayMode *a,
                        const struct NvKmsKapiDisplayMode *b) {
    return memcmp(&a->timings, &b->timings, sizeof(a->timings)) == 0;
}

/* The head's request: last applied config, with this commit's changes. */
static int head_update(const struct state *state, size_t index,
                       struct NvKmsKapiHeadRequestedConfig *request,
                       bool *modeset) {
    const struct drm_crtc *crtc = &drm_card.crtcs[index];
    const struct drm_crtc_state *next = &state->crtcs[index];
    *request = crtc->applied;
    memset(&request->flags, 0, sizeof(request->flags));
    memset(&request->cursorRequestedConfig.flags, 0,
           sizeof(request->cursorRequestedConfig.flags));
    for (size_t layer = 0; layer < NVKMS_KAPI_LAYER_MAX; ++layer)
        memset(&request->layerRequestedConfig[layer].flags, 0,
               sizeof(request->layerRequestedConfig[layer].flags));
    struct NvKmsKapiHeadModeSetConfig *mode = &request->modeSetConfig;
    struct NvKmsKapiHeadModeSetConfig old = *mode;
    mode->numDisplays = 0;
    for (size_t at = 0; at < drm_card.connector_count; ++at) {
        if (state->connectors[at].crtc != index + 1U)
            continue;
        struct drm_encoder *encoder =
            connector_encoder(&drm_card.connectors[at]);
        if (encoder == NULL ||
            mode->numDisplays >= NVKMS_KAPI_MAX_CLONE_DISPLAYS)
            return -E_INVAL;
        mode->displays[mode->numDisplays++] = encoder->display;
    }
    if (next->mode == NULL) {
        if (next->active || mode->numDisplays != 0)
            return -E_INVAL;
        memset(&mode->mode, 0, sizeof(mode->mode));
    } else {
        if (mode->numDisplays == 0)
            return -E_INVAL;
        mode_to_kapi((const struct drm_mode_modeinfo *)next->mode->data,
                     &mode->mode);
    }
    mode->bActive = next->active;
    mode->vrrEnabled = next->vrr;
    request->flags.activeChanged = old.bActive != mode->bActive;
    request->flags.displaysChanged =
        old.numDisplays != mode->numDisplays ||
        memcmp(old.displays, mode->displays,
               mode->numDisplays * sizeof(*mode->displays)) != 0;
    request->flags.modeChanged = !modes_equal(&old.mode, &mode->mode);
    if (request->flags.activeChanged || request->flags.displaysChanged ||
        request->flags.modeChanged)
        *modeset = true;
    bool async = (state->flags & DRM_MODE_PAGE_FLIP_ASYNC) != 0;
    for (size_t at = 0; at < drm_card.plane_count; ++at) {
        const struct drm_plane *plane = &drm_card.planes[at];
        if (plane->head != crtc->head ||
            (state->planes_touched & (UINT64_C(1) << at)) == 0)
            continue;
        int result = plane_check(plane, &state->planes[at], state);
        if (result != 0)
            return result;
        if (plane->type == DRM_PLANE_TYPE_CURSOR)
            result = cursor_update(plane, &state->planes[at],
                                   &request->cursorRequestedConfig);
        else
            result =
                layer_update(plane, &state->planes[at],
                             async && plane->type == DRM_PLANE_TYPE_PRIMARY,
                             &request->layerRequestedConfig[plane->layer]);
        if (result != 0)
            return result;
    }
    return 0;
}

/* Linux's nvidia-drm evicts efifb; here simple stops drawing into this GPU's
 * memory for as long as a client owns the display, then takes it back. */
static int ownership(void) {
    if (drm_card.owned)
        return 0;
    int result = nvidia_console_hold();
    if (result != AETHER_OK) {
        report(AETHER_LOG_ERROR,
               "nvidia-drm: cannot stop the boot console (%d)", result);
        return -E_BUSY;
    }
    if (!drm_card.kms->grabOwnership(drm_card.device)) {
        nvidia_console_release();
        report(AETHER_LOG_ERROR, "nvidia-drm: NVKMS refused display ownership");
        return -E_BUSY;
    }
    drm_card.owned = true;
    report(AETHER_LOG_INFO, "nvidia-drm: display taken from the boot console");
    return 0;
}

int drm_ownership(bool take) {
    if (take)
        return ownership();
    if (drm_card.owned) {
        drm_card.kms->releaseOwnership(drm_card.device);
        drm_card.owned = false;
        nvidia_console_release();
        report(AETHER_LOG_INFO, "nvidia-drm: display returned to the console");
    }
    return 0;
}

/* Hardware reports flips only for layers that were already showing. */
static bool will_flip(const struct state *state, size_t index) {
    if (!drm_card.crtcs[index].state.active)
        return false;
    for (size_t at = 0; at < drm_card.plane_count; ++at) {
        const struct drm_plane *plane = &drm_card.planes[at];
        if ((state->planes_touched & (UINT64_C(1) << at)) == 0 ||
            plane->type == DRM_PLANE_TYPE_CURSOR)
            continue;
        if (plane->state.crtc == index + 1U && plane->state.fb != NULL)
            return true;
    }
    return false;
}

static void swap_state(struct state *state) {
    for (size_t at = 0; at < drm_card.plane_count; ++at) {
        struct drm_plane_state *now = &drm_card.planes[at].state;
        if (now->fb != state->planes[at].fb) {
            drm_fb_get(state->planes[at].fb);
            drm_fb_put(now->fb);
        }
        *now = state->planes[at];
    }
    for (size_t at = 0; at < drm_card.crtc_count; ++at) {
        struct drm_crtc *crtc = &drm_card.crtcs[at];
        if (crtc->state.mode != state->crtcs[at].mode) {
            drm_blob_get(state->crtcs[at].mode);
            drm_blob_put(crtc->state.mode);
        }
        crtc->state = state->crtcs[at];
    }
    for (size_t at = 0; at < drm_card.connector_count; ++at) {
        struct drm_connector_state *now = &drm_card.connectors[at].state;
        *now = state->connectors[at];
        if (now->crtc == 0)
            now->dpms = DRM_MODE_DPMS_OFF;
        else
            now->dpms = drm_card.crtcs[now->crtc - 1U].state.active
                            ? DRM_MODE_DPMS_ON
                            : DRM_MODE_DPMS_OFF;
    }
}

/* Queue each touched CRTC's completion, as nvidia-drm-modeset.c does. */
static void queue_flips(const struct state *state, const bool *will) {
    for (size_t at = 0; at < drm_card.crtc_count; ++at) {
        if ((state->crtcs_touched & (1U << at)) == 0)
            continue;
        struct drm_crtc *crtc = &drm_card.crtcs[at];
        struct drm_flip *flip = ucalloc(1, sizeof(*flip));
        if (flip == NULL)
            continue;
        flip->file = state->file;
        flip->user_data = state->user_data;
        flip->event = (state->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
        ulock_lock(&drm_card.events);
        if (will[at]) {
            struct drm_flip **link = &crtc->flips;
            while (*link != NULL)
                link = &(*link)->next;
            *link = flip;
            flip = NULL;
        } else if (crtc->flips != NULL) {
            struct drm_flip *last = crtc->flips;
            while (last->next != NULL)
                last = last->next;
            flip->deferred = last->deferred;
            last->deferred = flip;
            flip = NULL;
        } else {
            send_flip_event(crtc, flip);
        }
        ulock_unlock(&drm_card.events);
        ufree(flip);
    }
}

static int commit(struct state *state, bool test, bool nonblock,
                  bool allow_modeset) {
    if ((state->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0)
        for (size_t at = 0; at < drm_card.crtc_count; ++at)
            if ((state->crtcs_touched & (1U << at)) != 0 &&
                !state->crtcs[at].active && !drm_card.crtcs[at].state.active)
                return -E_INVAL;
    struct NvKmsKapiRequestedModeSetConfig *config =
        ucalloc(1, sizeof(*config));
    struct NvKmsKapiModeSetReplyConfig *reply = ucalloc(1, sizeof(*reply));
    bool *will = ucalloc(drm_card.crtc_count + 1U, sizeof(*will));
    int result = config != NULL && reply != NULL && will != NULL ? 0 : -E_NOMEM;
    bool modeset = false;
    for (size_t at = 0; at < drm_card.crtc_count && result == 0; ++at) {
        if ((state->crtcs_touched & (1U << at)) == 0)
            continue;
        uint32_t head = drm_card.crtcs[at].head;
        config->headsMask |= 1U << head;
        result = head_update(state, at, &config->headRequestedConfig[head],
                             &modeset);
    }
    /* Planes outside a touched CRTC still have to be valid on their own. */
    for (size_t at = 0; at < drm_card.plane_count && result == 0; ++at)
        if ((state->planes_touched & (UINT64_C(1) << at)) != 0)
            result =
                plane_check(&drm_card.planes[at], &state->planes[at], state);
    if (result == 0 && modeset && !allow_modeset)
        result = -E_INVAL;
    if (result == 0 && nonblock && !test) {
        ulock_lock(&drm_card.events);
        for (size_t at = 0; at < drm_card.crtc_count; ++at)
            if ((state->crtcs_touched & (1U << at)) != 0 &&
                drm_card.crtcs[at].flips != NULL)
                result = -E_BUSY;
        ulock_unlock(&drm_card.events);
    }
    if (result == 0 && config->headsMask != 0) {
        result = ownership();
        if (result == 0 &&
            !drm_card.kms->applyModeSetConfig(drm_card.device, config, reply,
                                              test ? NV_FALSE : NV_TRUE)) {
            result = -E_INVAL;
            /* Test commits fail by design while a compositor probes. */
            if (!test)
                report(AETHER_LOG_ERROR, "nvidia-drm: NVKMS rejected a %s",
                       modeset ? "modeset" : "flip");
        }
    }
    if (result == 0 && !test) {
        for (size_t at = 0; at < drm_card.crtc_count; ++at) {
            if ((state->crtcs_touched & (1U << at)) == 0)
                continue;
            will[at] = will_flip(state, at);
            struct NvKmsKapiHeadRequestedConfig *applied =
                &drm_card.crtcs[at].applied;
            *applied = config->headRequestedConfig[drm_card.crtcs[at].head];
        }
        for (size_t at = 0; at < drm_card.crtc_count; ++at) {
            const struct drm_crtc_state *next = &state->crtcs[at];
            if ((state->crtcs_touched & (1U << at)) == 0 ||
                next->active == drm_card.crtcs[at].state.active)
                continue;
            if (next->active && next->mode != NULL) {
                const struct drm_mode_modeinfo *mode =
                    (const void *)next->mode->data;
                report(AETHER_LOG_INFO, "nvidia-drm: head %u on at %ux%u",
                       drm_card.crtcs[at].head, mode->hdisplay, mode->vdisplay);
            } else if (!next->active) {
                report(AETHER_LOG_INFO, "nvidia-drm: head %u off",
                       drm_card.crtcs[at].head);
            }
        }
        swap_state(state);
        for (size_t at = 0; at < drm_card.crtc_count; ++at)
            vblank_follow(&drm_card.crtcs[at]);
        queue_flips(state, will);
        if (!nonblock) {
            uint64_t deadline = now_ns() + FLIP_TIMEOUT_NS;
            for (size_t at = 0; at < drm_card.crtc_count; ++at) {
                struct drm_crtc *crtc = &drm_card.crtcs[at];
                if ((state->crtcs_touched & (1U << at)) == 0 ||
                    wait_for(flips_idle, crtc, deadline))
                    continue;
                ulock_lock(&drm_card.events);
                while (crtc->flips != NULL)
                    flip_done(crtc);
                ulock_unlock(&drm_card.events);
            }
        }
    }
    ufree(config);
    ufree(reply);
    ufree(will);
    return result;
}

/* Disable everything, as drm_atomic_helper_disable_all does. */
static void disable_all(void) {
    struct state state;
    if (state_begin(&state, NULL) != 0)
        return;
    for (size_t at = 0; at < drm_card.plane_count; ++at) {
        state.planes[at] = (struct drm_plane_state){0};
        touch_plane(&state, at);
    }
    for (size_t at = 0; at < drm_card.crtc_count; ++at) {
        state.crtcs[at] = (struct drm_crtc_state){0};
        touch_crtc(&state, (uint32_t)at + 1U);
    }
    for (size_t at = 0; at < drm_card.connector_count; ++at)
        state.connectors[at].crtc = 0;
    (void)commit(&state, false, false, true);
    state_free(&state);
}

void drm_kms_master_dropped(void) {
    if (!drm_card.owned)
        return;
    disable_all();
    (void)drm_ownership(false);
}

/* Take planes off a framebuffer going away; primaries take their CRTC. */
static void fb_unuse(struct drm_fb *fb) {
    bool used = false;
    for (size_t at = 0; at < drm_card.plane_count; ++at)
        used = used || drm_card.planes[at].state.fb == fb;
    if (!used)
        return;
    struct state state;
    if (state_begin(&state, NULL) != 0)
        return;
    for (size_t at = 0; at < drm_card.plane_count; ++at) {
        if (state.planes[at].fb != fb)
            continue;
        uint32_t crtc = state.planes[at].crtc;
        state.planes[at] = (struct drm_plane_state){0};
        touch_plane(&state, at);
        if (crtc == 0 || drm_card.planes[at].type != DRM_PLANE_TYPE_PRIMARY)
            continue;
        state.crtcs[crtc - 1U] = (struct drm_crtc_state){0};
        for (size_t c = 0; c < drm_card.connector_count; ++c)
            if (state.connectors[c].crtc == crtc)
                state.connectors[c].crtc = 0;
        for (size_t p = 0; p < drm_card.plane_count; ++p) {
            if (state.planes[p].crtc == crtc) {
                state.planes[p] = (struct drm_plane_state){0};
                touch_plane(&state, p);
            }
        }
    }
    (void)commit(&state, false, false, true);
    state_free(&state);
}

static void fb_remove(struct drm_fb *fb, bool unuse) {
    (void)uhashmap_remove(&drm_card.fbs, fb->id);
    fb->owner = NULL;
    if (unuse)
        fb_unuse(fb);
    drm_fb_put(fb);
}

static void forget_file_objects(struct drm_file *file) {
    for (size_t at = 0; at < drm_card.fbs.capacity;) {
        struct drm_fb *fb = drm_card.fbs.entries[at].value;
        if (fb != NULL && fb->owner == file) {
            fb_remove(fb, true);
            at = 0;
            continue;
        }
        ++at;
    }
    for (size_t at = 0; at < drm_card.blobs.capacity;) {
        struct drm_blob *blob = drm_card.blobs.entries[at].value;
        if (blob != NULL && blob->owner == file) {
            blob->owner = NULL;
            drm_blob_put(blob);
            at = 0;
            continue;
        }
        ++at;
    }
}

/* --- Framebuffers ------------------------------------------------------- */

static bool modifier_known(uint64_t modifier) {
    for (size_t at = 0; at < drm_card.modifier_count; ++at)
        if (drm_card.modifiers[at] == modifier)
            return true;
    return false;
}

static int fb_create(struct drm_file *file, struct drm_mode_fb_cmd2 *cmd) {
    const struct format *format = format_of(cmd->pixel_format);
    if (format == NULL || cmd->width == 0 || cmd->height == 0 ||
        (cmd->flags & ~DRM_MODE_FB_MODIFIERS) != 0)
        return -E_INVAL;
    const struct NvKmsKapiDeviceResourcesInfo *info = &drm_card.info;
    if (cmd->width > info->caps.maxWidthInPixels ||
        cmd->height > info->caps.maxHeightInPixels)
        return -E_INVAL;
    bool modifiers = (cmd->flags & DRM_MODE_FB_MODIFIERS) != 0;
    if (modifiers && !modifier_known(cmd->modifier[0]))
        return -E_INVAL;
    if (modifiers && (cmd->modifier[0] & 0x10U) != 0 &&
        ((cmd->modifier[0] >> 23) & 0x7U) != 0)
        return -E_INVAL;
    if (!uhashmap_reserve(&drm_card.fbs, drm_card.fbs.count + 1U))
        return -E_NOMEM;
    struct drm_fb *fb = ucalloc(1, sizeof(*fb));
    if (fb == NULL)
        return -E_NOMEM;
    fb->references = 1;
    fb->width = cmd->width;
    fb->height = cmd->height;
    fb->format = cmd->pixel_format;
    fb->flags = cmd->flags;
    fb->modifier = modifiers ? cmd->modifier[0] : DRM_FORMAT_MOD_INVALID;
    struct NvKmsKapiCreateSurfaceParams params = {0};
    bool scanout = true;
    int result = 0;
    for (size_t at = 0; at < format->planes && result == 0; ++at) {
        struct drm_gem *gem = drm_gem_lookup(file, cmd->handles[at]);
        if (gem == NULL || cmd->pitches[at] == 0 ||
            (uint64_t)cmd->offsets[at] +
                    (uint64_t)cmd->pitches[at] * (cmd->height - 1U) >=
                gem->size) {
            result = -E_INVAL;
            break;
        }
        ++gem->references;
        fb->gems[at] = gem;
        fb->handles[at] = cmd->handles[at];
        fb->pitches[at] = cmd->pitches[at];
        fb->offsets[at] = cmd->offsets[at];
        params.planes[at].memory = gem->memory;
        params.planes[at].offset = cmd->offsets[at];
        params.planes[at].pitch = cmd->pitches[at];
        if (!gem->vidmem && info->caps.hasVideoMemory)
            scanout = false;
    }
    if (result != 0) {
        drm_fb_put(fb);
        return result;
    }
    params.width = cmd->width;
    params.height = cmd->height;
    params.format = format->nvkms;
    if (modifiers) {
        params.explicit_layout = NV_TRUE;
        params.layout = (cmd->modifier[0] & 0x10U) != 0
                            ? NvKmsSurfaceMemoryLayoutBlockLinear
                            : NvKmsSurfaceMemoryLayoutPitch;
        params.log2GobsPerBlockY = (NvU8)(cmd->modifier[0] & 0xfU);
    }
    /* The display's minimum pitch is 256; legacy cursors assume 128. */
    if (params.width == 32 && params.height == 32 &&
        params.planes[0].pitch == 128)
        params.planes[0].pitch = 256;
    if (scanout) {
        fb->surface = drm_card.kms->createSurface(drm_card.device, &params);
        if (fb->surface == NULL) {
            drm_fb_put(fb);
            return -E_INVAL;
        }
    }
    fb->id = drm_allocate_id();
    fb->owner = file;
    (void)uhashmap_put(&drm_card.fbs, fb->id, fb);
    cmd->fb_id = fb->id;
    return 0;
}

static int legacy_format(uint32_t bpp, uint32_t depth, uint32_t *fourcc) {
    if (bpp == 32 && depth == 24)
        *fourcc = DRM_FOURCC('X', 'R', '2', '4');
    else if (bpp == 32 && depth == 32)
        *fourcc = DRM_FOURCC('A', 'R', '2', '4');
    else if (bpp == 32 && depth == 30)
        *fourcc = DRM_FOURCC('X', 'B', '3', '0');
    else if (bpp == 16 && depth == 16)
        *fourcc = DRM_FOURCC('R', 'G', '1', '6');
    else if (bpp == 16 && depth == 15)
        *fourcc = DRM_FOURCC('X', 'R', '1', '5');
    else
        return -E_INVAL;
    return 0;
}

static struct drm_fb *owned_fb(struct drm_file *file, uint32_t id) {
    struct drm_fb *fb = uhashmap_get(&drm_card.fbs, id);
    return fb != NULL && fb->owner == file ? fb : NULL;
}

static int get_fb(struct drm_file *file, uint32_t id,
                  struct drm_mode_fb_cmd2 *out) {
    struct drm_fb *fb = uhashmap_get(&drm_card.fbs, id);
    if (fb == NULL)
        return -E_NOENT;
    memset(out, 0, sizeof(*out));
    out->fb_id = fb->id;
    out->width = fb->width;
    out->height = fb->height;
    out->pixel_format = fb->format;
    out->flags = fb->flags;
    for (size_t at = 0; at < 4 && fb->gems[at] != NULL; ++at) {
        int result = drm_handle_create(file, fb->gems[at], &out->handles[at]);
        if (result != 0)
            return result;
        out->pitches[at] = fb->pitches[at];
        out->offsets[at] = fb->offsets[at];
        out->modifier[at] = fb->modifier;
    }
    return 0;
}

/* --- Queries ------------------------------------------------------------ */

static int copy_ids(uint64_t address, uint32_t room, const uint32_t *ids,
                    size_t count) {
    if (room < count || count == 0)
        return 0;
    return drm_copy_out(address, ids, count * sizeof(*ids));
}

static int get_resources(struct drm_file *file, struct drm_mode_card_res *res) {
    size_t total = drm_card.fbs.count + drm_card.crtc_count +
                   drm_card.connector_count + drm_card.encoder_count;
    uint32_t *ids = ucalloc(total + 1U, sizeof(*ids));
    if (ids == NULL)
        return -E_NOMEM;
    size_t fbs = 0;
    for (size_t at = 0; at < drm_card.fbs.capacity; ++at) {
        struct drm_fb *fb = drm_card.fbs.entries[at].value;
        if (fb != NULL && fb->owner == file)
            ids[fbs++] = fb->id;
    }
    uint32_t *crtcs = ids + fbs, *connectors = crtcs + drm_card.crtc_count;
    uint32_t *encoders = connectors + drm_card.connector_count;
    for (size_t at = 0; at < drm_card.crtc_count; ++at)
        crtcs[at] = drm_card.crtcs[at].id;
    for (size_t at = 0; at < drm_card.connector_count; ++at)
        connectors[at] = drm_card.connectors[at].id;
    for (size_t at = 0; at < drm_card.encoder_count; ++at)
        encoders[at] = drm_card.encoders[at].id;
    int result = copy_ids(res->fb_id_ptr, res->count_fbs, ids, fbs);
    if (result == 0)
        result = copy_ids(res->crtc_id_ptr, res->count_crtcs, crtcs,
                          drm_card.crtc_count);
    if (result == 0)
        result = copy_ids(res->connector_id_ptr, res->count_connectors,
                          connectors, drm_card.connector_count);
    if (result == 0)
        result = copy_ids(res->encoder_id_ptr, res->count_encoders, encoders,
                          drm_card.encoder_count);
    ufree(ids);
    res->count_fbs = (uint32_t)fbs;
    res->count_crtcs = (uint32_t)drm_card.crtc_count;
    res->count_connectors = (uint32_t)drm_card.connector_count;
    res->count_encoders = (uint32_t)drm_card.encoder_count;
    res->min_width = drm_card.info.caps.minWidthInPixels;
    res->max_width = drm_card.info.caps.maxWidthInPixels;
    res->min_height = drm_card.info.caps.minHeightInPixels;
    res->max_height = drm_card.info.caps.maxHeightInPixels;
    return result;
}

static int get_crtc(struct drm_mode_crtc *out) {
    size_t index = 0;
    struct drm_crtc *crtc = crtc_by_id(out->crtc_id, &index);
    if (crtc == NULL)
        return -E_NOENT;
    out->gamma_size = 0;
    out->fb_id = 0;
    out->x = out->y = 0;
    if (crtc->primary != SIZE_MAX) {
        const struct drm_plane_state *primary =
            &drm_card.planes[crtc->primary].state;
        if (primary->fb != NULL) {
            out->fb_id = primary->fb->id;
            out->x = primary->src_x >> 16;
            out->y = primary->src_y >> 16;
        }
    }
    out->mode_valid = crtc->state.mode != NULL;
    memset(&out->mode, 0, sizeof(out->mode));
    if (crtc->state.mode != NULL)
        memcpy(&out->mode, crtc->state.mode->data, sizeof(out->mode));
    return 0;
}

static uint32_t encoder_crtc(const struct drm_encoder *encoder) {
    const struct drm_connector *connector =
        &drm_card.connectors[encoder->connector];
    if (connector->state.crtc == 0 || connector_encoder(connector) != encoder)
        return 0;
    return drm_card.crtcs[connector->state.crtc - 1U].id;
}

static int get_encoder(struct drm_mode_get_encoder *out) {
    struct drm_encoder *encoder = encoder_by_id(out->encoder_id);
    if (encoder == NULL)
        return -E_NOENT;
    out->encoder_type = encoder->type;
    out->crtc_id = encoder_crtc(encoder);
    out->possible_crtcs = encoder->possible_crtcs;
    out->possible_clones = 0;
    return 0;
}

/* The properties an object shows this file, and their values. */
static size_t object_properties(struct drm_file *file, uint32_t id,
                                uint32_t type, uint32_t *props,
                                uint64_t *values) {
    size_t index = 0, count = 0;
    const enum drm_property *list = NULL;
    size_t length = 0;
    if ((type == DRM_MODE_OBJECT_ANY || type == DRM_MODE_OBJECT_PLANE) &&
        plane_by_id(id, &index) != NULL) {
        list = plane_properties;
        length = sizeof(plane_properties) / sizeof(*plane_properties);
        type = DRM_MODE_OBJECT_PLANE;
    } else if ((type == DRM_MODE_OBJECT_ANY || type == DRM_MODE_OBJECT_CRTC) &&
               crtc_by_id(id, &index) != NULL) {
        list = crtc_properties;
        length = sizeof(crtc_properties) / sizeof(*crtc_properties);
        type = DRM_MODE_OBJECT_CRTC;
    } else if ((type == DRM_MODE_OBJECT_ANY ||
                type == DRM_MODE_OBJECT_CONNECTOR) &&
               connector_by_id(id, &index) != NULL) {
        list = connector_properties;
        length = sizeof(connector_properties) / sizeof(*connector_properties);
        type = DRM_MODE_OBJECT_CONNECTOR;
    } else {
        return SIZE_MAX;
    }
    for (size_t at = 0; at < length; ++at) {
        enum drm_property property = list[at];
        if ((properties[property].flags & DRM_MODE_PROP_ATOMIC) != 0 &&
            !file->atomic)
            continue;
        uint64_t value = 0;
        if (type == DRM_MODE_OBJECT_PLANE) {
            const struct drm_plane *plane = &drm_card.planes[index];
            const struct drm_plane_state *s = &plane->state;
            switch (property) {
            case PROP_TYPE:
                value = plane->type;
                break;
            case PROP_FB_ID:
                value = s->fb != NULL ? s->fb->id : 0;
                break;
            case PROP_CRTC_ID:
                value = s->crtc != 0 ? drm_card.crtcs[s->crtc - 1U].id : 0;
                break;
            case PROP_SRC_X:
                value = s->src_x;
                break;
            case PROP_SRC_Y:
                value = s->src_y;
                break;
            case PROP_SRC_W:
                value = s->src_w;
                break;
            case PROP_SRC_H:
                value = s->src_h;
                break;
            case PROP_CRTC_X:
                value = (uint64_t)(int64_t)s->crtc_x;
                break;
            case PROP_CRTC_Y:
                value = (uint64_t)(int64_t)s->crtc_y;
                break;
            case PROP_CRTC_W:
                value = s->crtc_w;
                break;
            case PROP_CRTC_H:
                value = s->crtc_h;
                break;
            case PROP_IN_FORMATS:
                value = plane->in_formats != NULL ? plane->in_formats->id : 0;
                break;
            default:
                break;
            }
        } else if (type == DRM_MODE_OBJECT_CRTC) {
            const struct drm_crtc_state *s = &drm_card.crtcs[index].state;
            if (property == PROP_ACTIVE)
                value = s->active;
            else if (property == PROP_MODE_ID)
                value = s->mode != NULL ? s->mode->id : 0;
            else if (property == PROP_VRR_ENABLED)
                value = s->vrr;
        } else {
            const struct drm_connector *c = &drm_card.connectors[index];
            if (property == PROP_CRTC_ID)
                value = c->state.crtc != 0
                            ? drm_card.crtcs[c->state.crtc - 1U].id
                            : 0;
            else if (property == PROP_DPMS)
                value = c->state.dpms;
            else if (property == PROP_EDID)
                value = c->edid != NULL ? c->edid->id : 0;
        }
        if (props != NULL)
            props[count] = drm_property_id(property);
        if (values != NULL)
            values[count] = value;
        ++count;
    }
    return count;
}

static int copy_properties(struct drm_file *file, uint32_t id, uint32_t type,
                           uint32_t *room, uint64_t props_ptr,
                           uint64_t values_ptr) {
    uint32_t props[PROP_COUNT];
    uint64_t values[PROP_COUNT];
    size_t count = object_properties(file, id, type, props, values);
    if (count == SIZE_MAX)
        return -E_NOENT;
    int result = 0;
    if (*room >= count && count != 0) {
        result = drm_copy_out(props_ptr, props, count * sizeof(*props));
        if (result == 0)
            result = drm_copy_out(values_ptr, values, count * sizeof(*values));
    }
    *room = (uint32_t)count;
    return result;
}

static int get_connector(struct drm_file *file,
                         struct drm_mode_get_connector *out) {
    size_t index = 0;
    struct drm_connector *connector =
        connector_by_id(out->connector_id, &index);
    if (connector == NULL)
        return -E_NOENT;
    if (out->count_modes == 0 &&
        (drm_card.master == file ||
         connector->status == DRM_MODE_UNKNOWNCONNECTION))
        probe(connector);
    uint32_t *encoders =
        ucalloc(connector->encoder_count + 1U, sizeof(*encoders));
    if (encoders == NULL)
        return -E_NOMEM;
    for (size_t at = 0; at < connector->encoder_count; ++at)
        encoders[at] = drm_card.encoders[connector->encoders[at]].id;
    int result = copy_ids(out->encoders_ptr, out->count_encoders, encoders,
                          connector->encoder_count);
    ufree(encoders);
    if (result == 0 && out->count_modes >= connector->mode_count &&
        connector->mode_count != 0)
        result =
            drm_copy_out(out->modes_ptr, connector->modes,
                         connector->mode_count * sizeof(*connector->modes));
    if (result == 0)
        result = copy_properties(file, connector->id, DRM_MODE_OBJECT_CONNECTOR,
                                 &out->count_props, out->props_ptr,
                                 out->prop_values_ptr);
    out->count_encoders = (uint32_t)connector->encoder_count;
    out->count_modes = (uint32_t)connector->mode_count;
    struct drm_encoder *encoder =
        connector->state.crtc != 0 ? connector_encoder(connector) : NULL;
    out->encoder_id = encoder != NULL ? encoder->id : 0;
    out->connector_type = connector->type;
    out->connector_type_id = connector->type_id;
    out->connection = connector->status;
    out->mm_width = connector->width_mm;
    out->mm_height = connector->height_mm;
    out->subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
    out->pad = 0;
    return result;
}

static int get_plane_resources(struct drm_file *file,
                               struct drm_mode_get_plane_res *out) {
    uint32_t *ids = ucalloc(drm_card.plane_count + 1U, sizeof(*ids));
    if (ids == NULL)
        return -E_NOMEM;
    size_t count = 0;
    for (size_t at = 0; at < drm_card.plane_count; ++at)
        if (file->universal ||
            drm_card.planes[at].type == DRM_PLANE_TYPE_OVERLAY)
            ids[count++] = drm_card.planes[at].id;
    int result = copy_ids(out->plane_id_ptr, out->count_planes, ids, count);
    ufree(ids);
    out->count_planes = (uint32_t)count;
    return result;
}

static int get_plane(struct drm_mode_get_plane *out) {
    struct drm_plane *plane = plane_by_id(out->plane_id, NULL);
    if (plane == NULL)
        return -E_NOENT;
    const struct drm_plane_state *s = &plane->state;
    out->crtc_id = s->crtc != 0 ? drm_card.crtcs[s->crtc - 1U].id : 0;
    out->fb_id = s->fb != NULL ? s->fb->id : 0;
    out->possible_crtcs = 1U << plane->head;
    out->gamma_size = 0;
    int result = 0;
    if (out->count_format_types >= plane->format_count &&
        plane->format_count != 0)
        result = drm_copy_out(out->format_type_ptr, plane->formats,
                              plane->format_count * sizeof(uint32_t));
    out->count_format_types = (uint32_t)plane->format_count;
    return result;
}

static int get_property(struct drm_mode_get_property *out) {
    if (out->prop_id == 0 || out->prop_id > PROP_COUNT)
        return -E_NOENT;
    const struct property_info *info = &properties[out->prop_id - 1U];
    memset(out->name, 0, sizeof(out->name));
    size_t length = 0;
    while (info->name[length] != '\0' && length + 1U < sizeof(out->name))
        ++length;
    memcpy(out->name, info->name, length);
    out->flags = info->flags;
    uint64_t values[4];
    size_t value_count = 0;
    uint32_t kind =
        info->flags & ~(DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_IMMUTABLE);
    if (kind == DRM_MODE_PROP_RANGE || kind == DRM_MODE_PROP_SIGNED_RANGE) {
        values[0] = info->min;
        values[1] = info->max;
        value_count = 2;
    } else if (kind == DRM_MODE_PROP_OBJECT) {
        values[0] = info->min;
        value_count = 1;
    } else if (kind == DRM_MODE_PROP_ENUM) {
        for (size_t at = 0; at < info->count; ++at)
            values[at] = at;
        value_count = info->count;
    }
    int result = 0;
    if (out->count_values >= value_count && value_count != 0)
        result = drm_copy_out(out->values_ptr, values,
                              value_count * sizeof(*values));
    if (result == 0 && kind == DRM_MODE_PROP_ENUM &&
        out->count_enum_blobs >= info->count) {
        for (size_t at = 0; at < info->count && result == 0; ++at) {
            struct drm_mode_property_enum entry = {.value = at};
            size_t name = 0;
            while (info->names[at][name] != '\0' &&
                   name + 1U < sizeof(entry.name))
                ++name;
            memcpy(entry.name, info->names[at], name);
            result = drm_copy_out(out->enum_blob_ptr + at * sizeof(entry),
                                  &entry, sizeof(entry));
        }
    }
    out->count_values = (uint32_t)value_count;
    out->count_enum_blobs =
        kind == DRM_MODE_PROP_ENUM ? (uint32_t)info->count : 0;
    return result;
}

static int get_blob(struct drm_mode_get_blob *out) {
    struct drm_blob *blob = uhashmap_get(&drm_card.blobs, out->blob_id);
    if (blob == NULL)
        return -E_NOENT;
    int result = 0;
    if (out->length >= blob->length && blob->length != 0)
        result = drm_copy_out(out->data, blob->data, blob->length);
    out->length = blob->length;
    return result;
}

static int create_blob(struct drm_file *file,
                       struct drm_mode_create_blob *out) {
    if (out->length == 0 || out->length > BLOB_MAX)
        return -E_INVAL;
    void *data = umalloc(out->length);
    if (data == NULL)
        return -E_NOMEM;
    int result = drm_copy_in(data, out->data, out->length);
    struct drm_blob *blob =
        result == 0 ? drm_blob_create(file, data, out->length) : NULL;
    ufree(data);
    if (result != 0)
        return result;
    if (blob == NULL)
        return -E_NOMEM;
    out->blob_id = blob->id;
    return 0;
}

static int destroy_blob(struct drm_file *file, uint32_t id) {
    struct drm_blob *blob = uhashmap_get(&drm_card.blobs, id);
    if (blob == NULL)
        return -E_NOENT;
    if (blob->owner != file)
        return -E_PERM;
    blob->owner = NULL;
    drm_blob_put(blob);
    return 0;
}

/* --- Mode-setting requests ---------------------------------------------- */

static int atomic(struct drm_file *file, struct drm_mode_atomic *request) {
    if (!file->atomic || (request->flags & ~DRM_MODE_ATOMIC_FLAGS) != 0 ||
        request->reserved != 0)
        return -E_INVAL;
    if ((request->flags & DRM_MODE_PAGE_FLIP_ASYNC) != 0)
        return -E_INVAL;
    bool test = (request->flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0;
    if (test && (request->flags & DRM_MODE_PAGE_FLIP_EVENT) != 0)
        return -E_INVAL;
    if (request->count_objs > ATOMIC_PROPS_MAX)
        return -E_INVAL;
    uint32_t *objects = ucalloc(request->count_objs + 1U, sizeof(*objects));
    uint32_t *counts = ucalloc(request->count_objs + 1U, sizeof(*counts));
    struct state state;
    int result = objects != NULL && counts != NULL ? 0 : -E_NOMEM;
    if (result == 0)
        result = drm_copy_in(objects, request->objs_ptr,
                             request->count_objs * sizeof(*objects));
    if (result == 0)
        result = drm_copy_in(counts, request->count_props_ptr,
                             request->count_objs * sizeof(*counts));
    size_t total = 0;
    for (uint32_t at = 0; at < request->count_objs && result == 0; ++at) {
        total += counts[at];
        if (total > ATOMIC_PROPS_MAX)
            result = -E_INVAL;
    }
    uint32_t *props = NULL;
    uint64_t *values = NULL;
    if (result == 0) {
        props = ucalloc(total + 1U, sizeof(*props));
        values = ucalloc(total + 1U, sizeof(*values));
        if (props == NULL || values == NULL)
            result = -E_NOMEM;
    }
    if (result == 0)
        result = drm_copy_in(props, request->props_ptr, total * sizeof(*props));
    if (result == 0)
        result = drm_copy_in(values, request->prop_values_ptr,
                             total * sizeof(*values));
    bool began = false;
    if (result == 0) {
        result = state_begin(&state, file);
        began = result == 0;
    }
    size_t next = 0;
    for (uint32_t at = 0; at < request->count_objs && result == 0; ++at)
        for (uint32_t prop = 0; prop < counts[at] && result == 0;
             ++prop, ++next)
            result =
                set_property(&state, objects[at], props[next], values[next]);
    if (result == 0) {
        state.flags = request->flags;
        state.user_data = request->user_data;
    }
    if (result == 0)
        result = commit(&state, test,
                        (request->flags & DRM_MODE_ATOMIC_NONBLOCK) != 0,
                        (request->flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    if (began)
        state_free(&state);
    ufree(objects);
    ufree(counts);
    ufree(props);
    ufree(values);
    return result;
}

static int set_crtc(struct drm_file *file, struct drm_mode_crtc *request) {
    size_t index = 0;
    struct drm_crtc *crtc = crtc_by_id(request->crtc_id, &index);
    if (crtc == NULL)
        return -E_NOENT;
    if (request->count_connectors > drm_card.connector_count)
        return -E_INVAL;
    uint32_t *ids = ucalloc(request->count_connectors + 1U, sizeof(*ids));
    if (ids == NULL)
        return -E_NOMEM;
    int result = drm_copy_in(ids, request->set_connectors_ptr,
                             request->count_connectors * sizeof(*ids));
    struct state state;
    if (result == 0)
        result = state_begin(&state, file);
    if (result != 0) {
        ufree(ids);
        return result;
    }
    uint32_t number = (uint32_t)index + 1U;
    touch_crtc(&state, number);
    struct drm_plane_state *primary =
        crtc->primary != SIZE_MAX ? &state.planes[crtc->primary] : NULL;
    for (size_t at = 0; at < drm_card.connector_count; ++at)
        if (state.connectors[at].crtc == number)
            state.connectors[at].crtc = 0;
    if (!request->mode_valid) {
        state.crtcs[index] = (struct drm_crtc_state){0};
        for (size_t at = 0; at < drm_card.plane_count; ++at) {
            if (state.planes[at].crtc == number) {
                state.planes[at] = (struct drm_plane_state){0};
                touch_plane(&state, at);
            }
        }
    } else if (primary == NULL) {
        result = -E_INVAL;
    } else {
        struct drm_fb *fb = primary->fb;
        if (request->fb_id != UINT32_MAX) {
            fb = uhashmap_get(&drm_card.fbs, request->fb_id);
            if (fb == NULL)
                result = -E_NOENT;
        }
        struct drm_blob *mode =
            drm_blob_create(NULL, &request->mode, sizeof(request->mode));
        if (mode == NULL && result == 0)
            result = -E_NOMEM;
        for (uint32_t at = 0; at < request->count_connectors && result == 0;
             ++at) {
            size_t connector = 0;
            if (connector_by_id(ids[at], &connector) == NULL)
                result = -E_NOENT;
            else
                result = set_connector_property(&state, connector, PROP_CRTC_ID,
                                                crtc->id);
        }
        if (result == 0) {
            state.crtcs[index].active = true;
            state.crtcs[index].mode = mode;
            primary->fb = fb;
            primary->crtc = fb != NULL ? number : 0;
            primary->src_x = request->x << 16;
            primary->src_y = request->y << 16;
            primary->src_w = (uint32_t)request->mode.hdisplay << 16;
            primary->src_h = (uint32_t)request->mode.vdisplay << 16;
            primary->crtc_x = primary->crtc_y = 0;
            primary->crtc_w = request->mode.hdisplay;
            primary->crtc_h = request->mode.vdisplay;
            touch_plane(&state, crtc->primary);
            result = commit(&state, false, false, true);
        }
        /* The CRTC holds its own reference once committed. */
        drm_blob_put(mode);
    }
    if (!request->mode_valid && result == 0)
        result = commit(&state, false, false, true);
    state_free(&state);
    ufree(ids);
    return result;
}

static int page_flip(struct drm_file *file,
                     struct drm_mode_crtc_page_flip *request) {
    if ((request->flags & ~(uint32_t)DRM_MODE_PAGE_FLIP_EVENT) != 0)
        return -E_INVAL;
    size_t index = 0;
    struct drm_crtc *crtc = crtc_by_id(request->crtc_id, &index);
    if (crtc == NULL)
        return -E_NOENT;
    if (crtc->primary == SIZE_MAX || !crtc->state.active)
        return -E_INVAL;
    struct drm_fb *fb = uhashmap_get(&drm_card.fbs, request->fb_id);
    if (fb == NULL)
        return -E_NOENT;
    struct drm_plane_state *old = &drm_card.planes[crtc->primary].state;
    if (old->fb == NULL || old->fb->width != fb->width ||
        old->fb->height != fb->height)
        return -E_INVAL;
    struct state state;
    int result = state_begin(&state, file);
    if (result != 0)
        return result;
    state.planes[crtc->primary].fb = fb;
    touch_plane(&state, crtc->primary);
    state.flags = request->flags;
    state.user_data = request->user_data;
    result = commit(&state, false, true, false);
    state_free(&state);
    return result;
}

static int set_plane(struct drm_file *file, struct drm_mode_set_plane *req) {
    size_t index = 0;
    struct drm_plane *plane = plane_by_id(req->plane_id, &index);
    if (plane == NULL)
        return -E_NOENT;
    struct state state;
    int result = state_begin(&state, file);
    if (result != 0)
        return result;
    struct drm_plane_state *s = &state.planes[index];
    if (req->fb_id == 0) {
        *s = (struct drm_plane_state){0};
    } else {
        struct drm_fb *fb = uhashmap_get(&drm_card.fbs, req->fb_id);
        size_t crtc = 0;
        if (fb == NULL || crtc_by_id(req->crtc_id, &crtc) == NULL)
            result = -E_NOENT;
        else if (drm_card.crtcs[crtc].head != plane->head)
            result = -E_INVAL;
        else
            *s = (struct drm_plane_state){.fb = fb,
                                          .crtc = (uint32_t)crtc + 1U,
                                          .crtc_x = req->crtc_x,
                                          .crtc_y = req->crtc_y,
                                          .crtc_w = req->crtc_w,
                                          .crtc_h = req->crtc_h,
                                          .src_x = req->src_x,
                                          .src_y = req->src_y,
                                          .src_w = req->src_w,
                                          .src_h = req->src_h};
    }
    if (result == 0) {
        touch_plane(&state, index);
        result = commit(&state, false, false, false);
    }
    state_free(&state);
    return result;
}

static int cursor(struct drm_file *file, struct drm_mode_cursor2 *request) {
    if ((request->flags & (DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE)) == 0)
        return -E_INVAL;
    size_t index = 0;
    struct drm_crtc *crtc = crtc_by_id(request->crtc_id, &index);
    if (crtc == NULL)
        return -E_NOENT;
    if (crtc->cursor == SIZE_MAX)
        return -E_NOSYS;
    struct state state;
    int result = state_begin(&state, file);
    if (result != 0)
        return result;
    struct drm_plane_state *s = &state.planes[crtc->cursor];
    struct drm_fb *made = NULL;
    if ((request->flags & DRM_MODE_CURSOR_BO) != 0) {
        if (request->handle == 0) {
            *s = (struct drm_plane_state){0};
        } else {
            struct drm_mode_fb_cmd2 cmd = {.width = request->width,
                                           .height = request->height,
                                           .pixel_format =
                                               DRM_FOURCC('A', 'R', '2', '4'),
                                           .handles = {request->handle},
                                           .pitches = {request->width * 4U}};
            result = fb_create(file, &cmd);
            if (result == 0) {
                made = uhashmap_get(&drm_card.fbs, cmd.fb_id);
                /* Only the plane keeps it; it is no file's to remove. */
                (void)uhashmap_remove(&drm_card.fbs, made->id);
                made->owner = NULL;
                s->fb = made;
                s->crtc = (uint32_t)index + 1U;
                s->crtc_w = request->width;
                s->crtc_h = request->height;
                s->src_x = s->src_y = 0;
                s->src_w = request->width << 16;
                s->src_h = request->height << 16;
            }
        }
    }
    if ((request->flags & DRM_MODE_CURSOR_MOVE) != 0) {
        s->crtc_x = request->x;
        s->crtc_y = request->y;
    }
    if (result == 0) {
        touch_plane(&state, crtc->cursor);
        result = commit(&state, false, false, false);
    }
    drm_fb_put(made);
    state_free(&state);
    return result;
}

static int set_object_property(struct drm_file *file,
                               struct drm_mode_obj_set_property *request) {
    size_t index = 0;
    if (request->prop_id == drm_property_id(PROP_DPMS) &&
        connector_by_id(request->obj_id, &index) != NULL) {
        /* Legacy DPMS is the ACTIVE of the connector's CRTC. */
        if (request->value > DRM_MODE_DPMS_OFF)
            return -E_INVAL;
        uint32_t crtc = drm_card.connectors[index].state.crtc;
        if (crtc == 0) {
            drm_card.connectors[index].state.dpms = (uint32_t)request->value;
            return 0;
        }
        struct state state;
        int result = state_begin(&state, file);
        if (result != 0)
            return result;
        result = set_crtc_property(&state, crtc - 1U, PROP_ACTIVE,
                                   request->value == DRM_MODE_DPMS_ON);
        if (result == 0)
            result = commit(&state, false, false, true);
        state_free(&state);
        return result;
    }
    if (request->obj_type != DRM_MODE_OBJECT_ANY &&
        object_properties(file, request->obj_id, request->obj_type, NULL,
                          NULL) == SIZE_MAX)
        return -E_NOENT;
    struct state state;
    int result = state_begin(&state, file);
    if (result != 0)
        return result;
    result =
        set_property(&state, request->obj_id, request->prop_id, request->value);
    if (result == 0)
        result = commit(&state, false, false, true);
    state_free(&state);
    return result;
}

static int vblank_crtc(uint32_t type, struct drm_crtc **out) {
    uint32_t index =
        (type & _DRM_VBLANK_HIGH_CRTC_MASK) >> _DRM_VBLANK_HIGH_CRTC_SHIFT;
    if ((type & _DRM_VBLANK_SECONDARY) != 0)
        index = 1;
    if (index >= drm_card.crtc_count)
        return -E_INVAL;
    *out = &drm_card.crtcs[index];
    return (*out)->vblank_callback != NULL ? 0 : -E_INVAL;
}

struct vblank_wait {
    struct drm_crtc *crtc;
    uint64_t target;
};

static bool vblank_reached(void *argument) {
    struct vblank_wait *wait = argument;
    return wait->crtc->vblank_count >= wait->target ||
           wait->crtc->vblank_callback == NULL;
}

/* A client's 32-bit count, widened against the current one. */
static uint64_t widen(uint64_t now, uint32_t value) {
    return now + (uint64_t)(int64_t)(int32_t)(value - (uint32_t)now);
}

static int queue_sequence(struct drm_file *file, struct drm_crtc *crtc,
                          uint64_t target, uint64_t user_data, uint32_t type) {
    struct drm_sequence *s = ucalloc(1, sizeof(*s));
    if (s == NULL)
        return -E_NOMEM;
    s->file = file;
    s->target = target;
    s->user_data = user_data;
    s->type = type;
    ulock_lock(&drm_card.events);
    if (target <= crtc->vblank_count) {
        sequence_event(crtc, s);
        ufree(s);
    } else {
        s->next = crtc->sequences;
        crtc->sequences = s;
    }
    ulock_unlock(&drm_card.events);
    return 0;
}

static int wait_vblank(struct drm_file *file, union drm_wait_vblank *wait) {
    uint32_t type = wait->request.type;
    if ((type & _DRM_VBLANK_SIGNAL) != 0 ||
        (type & ~(_DRM_VBLANK_RELATIVE | _DRM_VBLANK_HIGH_CRTC_MASK |
                  _DRM_VBLANK_EVENT | _DRM_VBLANK_NEXTONMISS |
                  _DRM_VBLANK_SECONDARY | _DRM_VBLANK_FLIP)) != 0)
        return -E_INVAL;
    struct drm_crtc *crtc = NULL;
    int result = vblank_crtc(type, &crtc);
    if (result != 0)
        return result;
    ulock_lock(&drm_card.events);
    uint64_t now = crtc->vblank_count;
    ulock_unlock(&drm_card.events);
    uint64_t target = (type & _DRM_VBLANK_RELATIVE) != 0
                          ? now + wait->request.sequence
                          : widen(now, wait->request.sequence);
    if ((type & _DRM_VBLANK_NEXTONMISS) != 0 && target <= now)
        target = now + 1U;
    if ((type & _DRM_VBLANK_EVENT) != 0) {
        result = queue_sequence(file, crtc, target, wait->request.signal,
                                DRM_EVENT_VBLANK);
        wait->reply.sequence = (uint32_t)target;
        return result;
    }
    struct vblank_wait waiting = {crtc, target};
    if (!wait_for(vblank_reached, &waiting, now_ns() + FLIP_TIMEOUT_NS))
        return -E_BUSY;
    ulock_lock(&drm_card.events);
    uint64_t ns = crtc->vblank_ns;
    wait->reply.sequence = (uint32_t)crtc->vblank_count;
    ulock_unlock(&drm_card.events);
    wait->reply.tval_sec = (int64_t)(ns / UINT64_C(1000000000));
    wait->reply.tval_usec = (int64_t)(ns % UINT64_C(1000000000) / 1000U);
    return 0;
}

static int crtc_sequence(struct drm_crtc_get_sequence *out) {
    struct drm_crtc *crtc = crtc_by_id(out->crtc_id, NULL);
    if (crtc == NULL)
        return -E_NOENT;
    ulock_lock(&drm_card.events);
    out->active = crtc->state.active;
    out->sequence = crtc->vblank_count;
    out->sequence_ns = (int64_t)crtc->vblank_ns;
    ulock_unlock(&drm_card.events);
    return 0;
}

static int crtc_queue(struct drm_file *file,
                      struct drm_crtc_queue_sequence *request) {
    struct drm_crtc *crtc = crtc_by_id(request->crtc_id, NULL);
    if (crtc == NULL)
        return -E_NOENT;
    if ((request->flags &
         ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS)) != 0)
        return -E_INVAL;
    if (crtc->vblank_callback == NULL)
        return -E_INVAL;
    ulock_lock(&drm_card.events);
    uint64_t now = crtc->vblank_count;
    ulock_unlock(&drm_card.events);
    uint64_t target = (request->flags & DRM_CRTC_SEQUENCE_RELATIVE) != 0
                          ? now + request->sequence
                          : request->sequence;
    if ((request->flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) != 0 && target <= now)
        target = now + 1U;
    request->sequence = target;
    return queue_sequence(file, crtc, target, request->user_data,
                          DRM_EVENT_CRTC_SEQUENCE);
}

static bool needs_master(uint32_t number) {
    switch (number) {
    case DRM_NR_MODE_SETCRTC:
    case DRM_NR_MODE_CURSOR:
    case DRM_NR_MODE_CURSOR2:
    case DRM_NR_MODE_SETGAMMA:
    case DRM_NR_MODE_SETPROPERTY:
    case DRM_NR_MODE_PAGE_FLIP:
    case DRM_NR_MODE_SETPLANE:
    case DRM_NR_MODE_OBJ_SETPROPERTY:
    case DRM_NR_MODE_DIRTYFB:
    case DRM_NR_MODE_ATOMIC:
        return true;
    default:
        return false;
    }
}

static int64_t nvidia_dpy(uint32_t number, void *argument) {
    if (number == DRM_COMMAND_BASE + DRM_NVIDIA_GET_DPY_ID_FOR_CONNECTOR_ID) {
        struct drm_nvidia_get_dpy_id_for_connector_id_params *p = argument;
        struct drm_connector *connector = connector_by_id(p->connectorId, NULL);
        struct drm_encoder *encoder =
            connector != NULL ? connector_encoder(connector) : NULL;
        if (encoder == NULL)
            return -E_INVAL;
        p->dpyId = encoder->display;
        return 0;
    }
    struct drm_nvidia_get_connector_id_for_dpy_id_params *p = argument;
    for (size_t at = 0; at < drm_card.encoder_count; ++at) {
        if (drm_card.encoders[at].display == p->dpyId) {
            p->connectorId =
                drm_card.connectors[drm_card.encoders[at].connector].id;
            return 0;
        }
    }
    return -E_INVAL;
}

int64_t drm_kms_ioctl(struct drm_file *file, uint32_t number, void *argument,
                      size_t size) {
    (void)size;
    static bool refused, contested;
    if (needs_master(number) && drm_card.master != file) {
        if (!refused)
            report(AETHER_LOG_ERROR,
                   "nvidia-drm: refused a modeset from a client that is not "
                   "DRM master");
        refused = true;
        return -E_ACCES;
    }
    switch (number) {
    case DRM_NR_SET_MASTER:
        if (drm_card.master != NULL && drm_card.master != file) {
            if (!contested)
                report(AETHER_LOG_ERROR,
                       "nvidia-drm: SET_MASTER refused: another open file of "
                       "the card is master");
            contested = true;
            return -E_BUSY;
        }
        drm_card.master = file;
        return 0;
    case DRM_NR_DROP_MASTER:
        if (drm_card.master != file)
            return -E_INVAL;
        drm_card.master = NULL;
        drm_kms_master_dropped();
        return 0;
    case DRM_NR_WAIT_VBLANK:
        return wait_vblank(file, argument);
    case DRM_NR_CRTC_GET_SEQUENCE:
        return crtc_sequence(argument);
    case DRM_NR_CRTC_QUEUE_SEQUENCE:
        return crtc_queue(file, argument);
    case DRM_NR_MODE_GETRESOURCES:
        return get_resources(file, argument);
    case DRM_NR_MODE_GETCRTC:
        return get_crtc(argument);
    case DRM_NR_MODE_SETCRTC:
        return set_crtc(file, argument);
    case DRM_NR_MODE_CURSOR: {
        struct drm_mode_cursor2 request = {0};
        memcpy(&request, argument, sizeof(struct drm_mode_cursor));
        return cursor(file, &request);
    }
    case DRM_NR_MODE_CURSOR2:
        return cursor(file, argument);
    case DRM_NR_MODE_GETGAMMA:
    case DRM_NR_MODE_SETGAMMA:
        return -E_NOSYS;
    case DRM_NR_MODE_GETENCODER:
        return get_encoder(argument);
    case DRM_NR_MODE_GETCONNECTOR:
        return get_connector(file, argument);
    case DRM_NR_MODE_GETPROPERTY:
        return get_property(argument);
    case DRM_NR_MODE_SETPROPERTY: {
        struct drm_mode_connector_set_property *set = argument;
        struct drm_mode_obj_set_property request = {
            .value = set->value,
            .prop_id = set->prop_id,
            .obj_id = set->connector_id,
            .obj_type = DRM_MODE_OBJECT_CONNECTOR};
        return set_object_property(file, &request);
    }
    case DRM_NR_MODE_GETPROPBLOB:
        return get_blob(argument);
    case DRM_NR_MODE_GETFB: {
        struct drm_mode_fb_cmd *out = argument;
        struct drm_mode_fb_cmd2 full;
        int result = get_fb(file, out->fb_id, &full);
        if (result != 0)
            return result;
        out->width = full.width;
        out->height = full.height;
        out->pitch = full.pitches[0];
        out->bpp = full.pixel_format == DRM_FOURCC('R', 'G', '1', '6') ||
                           full.pixel_format == DRM_FOURCC('X', 'R', '1', '5')
                       ? 16
                       : 32;
        out->depth = full.pixel_format == DRM_FOURCC('A', 'R', '2', '4') ? 32
                     : out->bpp == 16                                    ? 16
                                                                         : 24;
        out->handle = full.handles[0];
        return 0;
    }
    case DRM_NR_MODE_GETFB2: {
        struct drm_mode_fb_cmd2 *out = argument;
        return get_fb(file, out->fb_id, out);
    }
    case DRM_NR_MODE_ADDFB: {
        struct drm_mode_fb_cmd *legacy = argument;
        struct drm_mode_fb_cmd2 cmd = {.width = legacy->width,
                                       .height = legacy->height,
                                       .handles = {legacy->handle},
                                       .pitches = {legacy->pitch}};
        int result =
            legacy_format(legacy->bpp, legacy->depth, &cmd.pixel_format);
        if (result == 0)
            result = fb_create(file, &cmd);
        legacy->fb_id = cmd.fb_id;
        return result;
    }
    case DRM_NR_MODE_ADDFB2:
        return fb_create(file, argument);
    case DRM_NR_MODE_RMFB:
    case DRM_NR_MODE_CLOSEFB: {
        struct drm_fb *fb = owned_fb(file, *(uint32_t *)argument);
        if (fb == NULL)
            return -E_NOENT;
        fb_remove(fb, number == DRM_NR_MODE_RMFB);
        return 0;
    }
    case DRM_NR_MODE_PAGE_FLIP:
        return page_flip(file, argument);
    case DRM_NR_MODE_DIRTYFB:
        /* Scanout reads the buffer directly; there is nothing to flush. */
        return -E_NOSYS;
    case DRM_NR_MODE_GETPLANERESOURCES:
        return get_plane_resources(file, argument);
    case DRM_NR_MODE_GETPLANE:
        return get_plane(argument);
    case DRM_NR_MODE_SETPLANE:
        return set_plane(file, argument);
    case DRM_NR_MODE_OBJ_GETPROPERTIES: {
        struct drm_mode_obj_get_properties *out = argument;
        return copy_properties(file, out->obj_id, out->obj_type,
                               &out->count_props, out->props_ptr,
                               out->prop_values_ptr);
    }
    case DRM_NR_MODE_OBJ_SETPROPERTY:
        return set_object_property(file, argument);
    case DRM_NR_MODE_ATOMIC:
        return atomic(file, argument);
    case DRM_NR_MODE_CREATEPROPBLOB:
        return create_blob(file, argument);
    case DRM_NR_MODE_DESTROYPROPBLOB:
        return destroy_blob(file, *(uint32_t *)argument);
    case DRM_COMMAND_BASE + DRM_NVIDIA_GET_DPY_ID_FOR_CONNECTOR_ID:
    case DRM_COMMAND_BASE + DRM_NVIDIA_GET_CONNECTOR_ID_FOR_DPY_ID:
        return nvidia_dpy(number, argument);
    default:
        return -E_INVAL;
    }
}
