#ifndef AETHER_NVIDIA_DRM_H
#define AETHER_NVIDIA_DRM_H

#include "drm-uapi.h"
#include "kms.h"
#include "server.h"

#include <aether/hashmap.h>
#include <aether/lock.h>
#include <stdatomic.h>

/* nvidia-drm over NVKMS KAPI: one card for the first GPU, reached through
 * cdev major 226 as `card<n>` and `renderD<128+n>`. */

#define E_PERM 1
#define E_NOENT 2
#define E_INTR 4
#define E_IO 5
#define E_BADF 9
#define E_AGAIN 11
#define E_NOMEM 12
#define E_ACCES 13
#define E_FAULT 14
#define E_BUSY 16
#define E_EXIST 17
#define E_NODEV 19
#define E_INVAL 22
#define E_NOSPC 28
#define E_NOTTY 25
#define E_RANGE 34
#define E_NOSYS 38
#define E_OPNOTSUPP 95
#define E_TIMEDOUT 110

#define DRM_RENDER_BASE 128U

struct drm_file;

struct drm_blob {
    uint32_t id;
    uint32_t length;
    size_t references;
    /* The file that made it, or NULL for the driver's own. */
    struct drm_file *owner;
    uint8_t data[];
};

struct drm_gem {
    size_t references;
    struct NvKmsKapiMemory *memory;
    uint64_t size;
    uint32_t type;
    bool vidmem;
    /* Sysmem: KAPI's page addresses; vidmem: the BAR address once mapped. */
    NvU64 *pages;
    NvU32 page_count;
    void *physical;
    bool mapped;
    /* A DMA page standing in for vidmem the BAR cannot map, in a dma-buf only
     * this card imports, as on Linux; its address identifies the buffer. */
    aether_handle_t token;
    uint64_t token_address;
    /* The fake mmap offset, or 0 before one was asked for. */
    uint64_t map_offset;
};

struct drm_fb {
    uint32_t id;
    size_t references;
    struct drm_file *owner;
    uint32_t width, height, format, flags;
    uint32_t handles[4], pitches[4], offsets[4];
    uint64_t modifier;
    struct drm_gem *gems[4];
    struct NvKmsKapiSurface *surface;
};

struct drm_plane_state {
    struct drm_fb *fb;
    /* The CRTC's index plus one, or 0 when the plane is off. */
    uint32_t crtc;
    int32_t crtc_x, crtc_y;
    uint32_t crtc_w, crtc_h;
    uint32_t src_x, src_y, src_w, src_h;
};

struct drm_plane {
    uint32_t id, type, head, layer;
    uint32_t *formats;
    size_t format_count;
    struct drm_blob *in_formats;
    enum NvKmsCompositionBlendingMode blending;
    struct drm_plane_state state;
};

struct drm_crtc_state {
    bool active, vrr;
    struct drm_blob *mode;
};

/* A commit's completion, owed to `file` when its flip lands. */
struct drm_flip {
    struct drm_flip *next;
    struct drm_flip *deferred;
    struct drm_file *file;
    uint64_t user_data;
    bool event;
};

struct drm_crtc {
    uint32_t id, head;
    struct drm_crtc_state state;
    size_t primary, cursor;
    /* What KAPI was last told for this head. */
    struct NvKmsKapiHeadRequestedConfig applied;
    /* Guarded by the events lock. */
    struct drm_flip *flips;
    uint64_t vblank_count, vblank_ns;
    struct NvKmsKapiVblankIntrCallback *vblank_callback;
    struct drm_sequence *sequences;
};

struct drm_encoder {
    uint32_t id, type, possible_crtcs;
    NvKmsKapiDisplay display;
    size_t connector;
};

struct drm_connector_state {
    uint32_t crtc;
    uint32_t dpms;
};

struct drm_connector {
    uint32_t id, type, type_id;
    NvKmsKapiConnector handle;
    size_t *encoders;
    size_t encoder_count;
    uint32_t status;
    /* The encoder whose display was found by the last probe. */
    size_t detected;
    struct drm_mode_modeinfo *modes;
    size_t mode_count;
    struct drm_blob *edid;
    uint32_t width_mm, height_mm;
    struct drm_connector_state state;
};

/* A vblank event a file asked for, waiting for its count. */
struct drm_sequence {
    struct drm_sequence *next;
    struct drm_file *file;
    uint64_t target, user_data;
    uint32_t type;
};

struct drm_event_node {
    struct drm_event_node *next;
    size_t length;
    uint8_t data[];
};

struct drm_file {
    struct drm_file *next;
    struct cdev_file *cdev;
    bool render, atomic, universal;
    struct uhashmap handles;
    uint32_t next_handle;
    uint64_t unique_id;
    /* Guarded by the events lock. */
    struct drm_event_node *head, *tail;
    size_t event_bytes;
    bool closing;
};

enum drm_property {
    PROP_TYPE,
    PROP_FB_ID,
    PROP_CRTC_ID,
    PROP_SRC_X,
    PROP_SRC_Y,
    PROP_SRC_W,
    PROP_SRC_H,
    PROP_CRTC_X,
    PROP_CRTC_Y,
    PROP_CRTC_W,
    PROP_CRTC_H,
    PROP_IN_FORMATS,
    PROP_ACTIVE,
    PROP_MODE_ID,
    PROP_VRR_ENABLED,
    PROP_DPMS,
    PROP_EDID,
    PROP_LINK_STATUS,
    PROP_NON_DESKTOP,
    PROP_COUNT,
};

struct drm_card {
    /* Everything but what the events lock guards. */
    struct ulock lock;
    struct ulock events;
    const struct NvKmsKapiFunctionsTable *kms;
    struct NvKmsKapiDevice *device;
    struct nvidia_device *gpu;
    struct NvKmsKapiDeviceResourcesInfo info;
    uint64_t *modifiers;
    size_t modifier_count;
    struct drm_crtc *crtcs;
    size_t crtc_count;
    struct drm_plane *planes;
    size_t plane_count;
    struct drm_encoder *encoders;
    size_t encoder_count;
    struct drm_connector *connectors;
    size_t connector_count;
    struct uhashmap blobs, fbs, maps;
    uint32_t next_id;
    uint64_t next_map, next_unique;
    struct drm_file *files;
    struct drm_file *master;
    bool owned;
    /* Bumped and woken when a flip or vblank lands. */
    atomic_uint flip_sequence;
};

extern struct drm_card drm_card;

/* Properties take ids 1..PROP_COUNT; objects are numbered after them. */
static inline uint32_t drm_property_id(enum drm_property property) {
    return 1U + (uint32_t)property;
}

/* drm.c */
uint32_t drm_allocate_id(void);
struct drm_blob *drm_blob_create(struct drm_file *owner, const void *data,
                                 size_t length);
struct drm_blob *drm_blob_get(struct drm_blob *blob);
void drm_blob_put(struct drm_blob *blob);
struct drm_fb *drm_fb_get(struct drm_fb *fb);
void drm_fb_put(struct drm_fb *fb);
struct drm_gem *drm_gem_lookup(struct drm_file *file, uint32_t handle);
int drm_handle_create(struct drm_file *file, struct drm_gem *gem,
                      uint32_t *out);
void drm_gem_put(struct drm_gem *gem);
uint32_t drm_lease_hold(uint64_t address, uint64_t size);
void drm_lease_release(uint32_t id);
void drm_queue_event(struct drm_file *file, const void *event, size_t length);
int drm_copy_out(uint64_t address, const void *source, size_t length);
int drm_copy_in(void *destination, uint64_t address, size_t length);

/* drm-kms.c */
int drm_kms_init(void);
int64_t drm_kms_ioctl(struct drm_file *file, uint32_t number, void *argument,
                      size_t size);
void drm_kms_event(const struct NvKmsKapiEvent *event);
void drm_kms_file_closed(struct drm_file *file);
void drm_kms_master_dropped(void);
int drm_ownership(bool take);

#endif
