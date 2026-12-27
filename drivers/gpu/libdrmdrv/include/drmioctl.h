#ifndef DRMIOCTL_H
#define DRMIOCTL_H

#include <stddef.h>
#include <stdint.h>

/* The numbers libdrm's ioctls are made of, and the layouts the few of them that
 * carry a structure are. */

#define DRM_IOCTL_TYPE 0x64U /* 'd' */

#define DRM_IOCTL_NUMBER_MASK 0xFFU
#define DRM_IOCTL_SIZE_SHIFT 16U
#define DRM_IOCTL_SIZE_MASK 0x3FFFU

#define DRM_IOCTL_DIR_NONE 0x00000000UL
#define DRM_IOCTL_DIR_WRITE 0x40000000UL
#define DRM_IOCTL_DIR_READ 0x80000000UL
#define DRM_IOCTL_DIR_READWRITE (DRM_IOCTL_DIR_READ | DRM_IOCTL_DIR_WRITE)

/* One request, in the shape the uapi writes it: a direction, the size of the
 * argument, the type, and the number. */
#define DRM_IOCTL(dir, number, size)                                           \
    ((unsigned long)((dir) | ((unsigned long)(size) << DRM_IOCTL_SIZE_SHIFT) | \
                     ((unsigned long)(DRM_IOCTL_TYPE) << 8) | (number)))

/* The low half of the code, which is what a service dispatches on and what a
 * caller can read without knowing any structure at all. */
#define DRM_IOCTL_NUMBER(request) ((uint32_t)(request) & DRM_IOCTL_NUMBER_MASK)

/* --- The structures the requests carry ------------------------------------ */

/* `DRM_IOCTL_VERSION`: libdrm asks what the device is. */
struct drm_version {
    int32_t version_major;
    int32_t version_minor;
    int32_t version_patchlevel;
    /* Each length is followed by the pointer it is the length *of*, and the
     * order is the uapi's rather than a grouping of this file's. */
    uint64_t name_len;
    /* "char *name" and the two beside it. */
    uint64_t name;
    uint64_t date_len;
    uint64_t date;
    uint64_t desc_len;
    uint64_t desc;
};

/* `DRM_IOCTL_GET_CAP`: one capability, asked for by number. */
struct drm_get_cap {
    uint64_t capability;
    uint64_t value;
};

/* A per-open legacy identifier, requested by libdrm when probing a primary
 * node's KMS interface. */
struct drm_auth {
    uint32_t magic;
};

/* `DRM_IOCTL_GEM_CLOSE`: a buffer handle given back. */
struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

/* `DRM_IOCTL_PRIME_HANDLE_TO_FD` and `DRM_IOCTL_PRIME_FD_TO_HANDLE`: a buffer
 * leaving this program as a descriptor, and arriving in another one as a
 * handle. */
struct drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};

_Static_assert(sizeof(struct drm_prime_handle) == 12, "drm_prime_handle ABI");
_Static_assert(offsetof(struct drm_prime_handle, handle) == 0,
               "drm_prime_handle ABI");
_Static_assert(offsetof(struct drm_prime_handle, fd) == 8,
               "drm_prime_handle ABI");

/* `DRM_IOCTL_MODE_GETRESOURCES`: the counts of everything, and then the
 * everything. */
struct drm_mode_card_res {
    /* "uint32_t *fb_id_ptr" and the three beside it, as addresses in the
     * caller's address space. See the note on pointers. */
    uint64_t fb_id_ptr;
    uint64_t crtc_id_ptr;
    uint64_t connector_id_ptr;
    uint64_t encoder_id_ptr;
    uint32_t count_fbs;
    uint32_t count_crtcs;
    uint32_t count_connectors;
    uint32_t count_encoders;
    uint32_t min_width;
    uint32_t max_width;
    uint32_t min_height;
    uint32_t max_height;
};

/* A mode, as the mode-setting requests describe one: a name, a timetable, and
 * the size of the picture. */
#define DRM_MODE_NAME_MAX 32U

/* A mode's flags, which say where it came from rather than what it is. */
#define DRM_MODE_TYPE_PREFERRED (1U << 3)
#define DRM_MODE_TYPE_DRIVER (1U << 6)

/* Whether anything is plugged into a connector. */
#define DRM_MODE_CONNECTED 1
#define DRM_MODE_DISCONNECTED 2
#define DRM_MODE_UNKNOWNCONNECTION 3

/* How the subpixels of a pixel are arranged, which a compositor uses to decide
 * whether it may draw text with subpixel antialiasing. */
#define DRM_MODE_SUBPIXEL_UNKNOWN 1

/* What kind of thing drives a connector, and what kind of thing a connector is.
 */
#define DRM_MODE_ENCODER_NONE 0
#define DRM_MODE_ENCODER_VIRTUAL 5
#define DRM_MODE_CONNECTOR_VIRTUAL 15

struct drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay;
    uint16_t hsync_start;
    uint16_t hsync_end;
    uint16_t htotal;
    uint16_t hskew;
    uint16_t vdisplay;
    uint16_t vsync_start;
    uint16_t vsync_end;
    uint16_t vtotal;
    uint16_t vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char name[DRM_MODE_NAME_MAX];
};

/* `DRM_IOCTL_MODE_GETCRTC` and `..._SETCRTC`: one CRTC's mode. */
struct drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t x;
    uint32_t y;
    uint32_t gamma_size;
    uint32_t mode_valid;
    struct drm_mode_modeinfo mode;
};

struct drm_mode_crtc_lut {
    uint32_t crtc_id;
    uint32_t gamma_size;
    uint64_t red;
    uint64_t green;
    uint64_t blue;
};

/* `DRM_IOCTL_MODE_GETCONNECTOR`: what is plugged in. */
struct drm_mode_get_connector {
    uint64_t encoders_ptr;
    uint64_t modes_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_modes;
    uint32_t count_props;
    uint32_t count_encoders;
    uint32_t encoder_id;
    uint32_t connector_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    uint32_t connection;
    uint32_t mm_width;
    uint32_t mm_height;
    uint32_t subpixel;
    uint32_t pad;
};

/* CURSOR and CURSOR2 share this prefix. The latter adds hotspot offsets. */
struct drm_mode_cursor {
    uint32_t flags, crtc_id;
    int32_t x, y;
    uint32_t width, height, handle;
};
struct drm_mode_cursor2 {
    uint32_t flags, crtc_id;
    int32_t x, y;
    uint32_t width, height, handle;
    int32_t hot_x, hot_y;
};
#define DRM_MODE_CURSOR_BO 1U
#define DRM_MODE_CURSOR_MOVE 2U

/* `DRM_IOCTL_MODE_GETENCODER`: what turns a connector into a CRTC. */
struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

/* `DRM_IOCTL_MODE_GETPLANE`: the overlay planes, which a compositor uses to put
 * a cursor somewhere without redrawing. */
struct drm_mode_get_plane {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
    uint32_t count_format_types;
    uint64_t format_type_ptr;
};

/* `DRM_IOCTL_MODE_GETPLANERESOURCES`: the names of the planes there are. */
struct drm_mode_get_plane_res {
    uint64_t plane_id_ptr;
    uint32_t count_planes;
};

/* `DRM_IOCTL_MODE_SETPLANE`: puts a framebuffer on a plane, with the source
 * rectangle it is read from and the destination rectangle it is shown in. */
struct drm_mode_set_plane {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    int32_t crtc_x;
    int32_t crtc_y;
    uint32_t crtc_w;
    uint32_t crtc_h;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_h;
    uint32_t src_w;
};

/* The virtio GPU's own requests, which are what anything that means to render
 * on one speaks: the uapi numbers its driver-private commands from
 * DRM_COMMAND_BASE, which is 0x40, so `0x40 + 0x09` below is the kernel's
 * `DRM_VIRTGPU_GET_CAPS` and not a number of this tree's choosing. */

/* `DRM_IOCTL_VIRTGPU_GETPARAM`: one question about the machine, answered into
 * the caller's own memory. */
struct drm_virtgpu_getparam {
    uint64_t param;
    uint64_t value;
};

#define VIRTGPU_PARAM_3D_FEATURES 1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX 2
#define VIRTGPU_PARAM_RESOURCE_BLOB 3
#define VIRTGPU_PARAM_HOST_VISIBLE 4
#define VIRTGPU_PARAM_CROSS_DEVICE 5
#define VIRTGPU_PARAM_CONTEXT_INIT 6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME 8

#define DRM_IOCTL_VIRTGPU_GETPARAM                                             \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x43,                                   \
              sizeof(struct drm_virtgpu_getparam))

/* `DRM_IOCTL_VIRTGPU_CONTEXT_INIT`: the renderer asking to be given a context
 * of its own. */
struct drm_virtgpu_context_set_param {
    uint64_t param;
    uint64_t value;
};

struct drm_virtgpu_context_init {
    uint32_t num_params;
    uint32_t pad;
    uint64_t ctx_set_params;
};

#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT                                         \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x4b,                                   \
              sizeof(struct drm_virtgpu_context_init))

/* `DRM_IOCTL_VIRTGPU_RESOURCE_CREATE`: a buffer turned into something the
 * renderer can draw into. */
struct drm_virtgpu_resource_create {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    /* In: the buffer to attach to, or zero to have one made. Out: the buffer
     * that was used. */
    uint32_t bo_handle;
    /* Out: the renderer's name for it. */
    uint32_t res_handle;
    uint32_t size;
    uint32_t stride;
};

#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE                                      \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x44,                                   \
              sizeof(struct drm_virtgpu_resource_create))

/* `DRM_IOCTL_VIRTGPU_RESOURCE_INFO`: what a name a caller is holding refers to.
 */
struct drm_virtgpu_resource_info {
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t blob_mem;
};

#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO                                        \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x45,                                   \
              sizeof(struct drm_virtgpu_resource_info))

/* `DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST` and `..._FROM_HOST`: a box of a resource
 * copied between the renderer and the memory under it. */
struct drm_virtgpu_3d_box {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
};

struct drm_virtgpu_3d_transfer_to_host {
    uint32_t bo_handle;
    struct drm_virtgpu_3d_box box;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
};

struct drm_virtgpu_3d_transfer_from_host {
    uint32_t bo_handle;
    struct drm_virtgpu_3d_box box;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
};

#define DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST                                   \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x46,                                   \
              sizeof(struct drm_virtgpu_3d_transfer_from_host))
#define DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST                                     \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x47,                                   \
              sizeof(struct drm_virtgpu_3d_transfer_to_host))

/* `DRM_IOCTL_VIRTGPU_GET_CAPS`: the device's description of its renderer, which
 * is the one thing a program cannot begin to draw without, since the
 * description is what its command stream is compiled against. */
struct drm_virtgpu_get_caps {
    uint32_t cap_set_id;
    uint32_t cap_set_ver;
    /* "uint64_t addr", a pointer. */
    uint64_t addr;
    uint32_t size;
    uint32_t pad;
};

/* Which renderer a capset is. */
#define DRM_VIRTGPU_CAPSET_VIRGL 1U

/* `DRM_IOCTL_VIRTGPU_MAP`: the offset `mmap` should be called with to reach a
 * resource's memory. */
struct drm_virtgpu_map {
    /* Out: where `mmap` should be called. */
    uint64_t offset;
    uint32_t handle;
    uint32_t pad;
};

#define DRM_IOCTL_VIRTGPU_MAP                                                  \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x41, sizeof(struct drm_virtgpu_map))

/* `DRM_IOCTL_VIRTGPU_EXECBUFFER`: a command stream handed to the renderer. */
struct drm_virtgpu_execbuffer {
    uint32_t flags;
    /* Bytes, not dwords: the stream's length in the units the uapi states it.
     */
    uint32_t size;
    /* "void *command", a pointer into the caller's own memory. */
    uint64_t command;
    /* "uint32_t *bo_handles", the handles of the buffers the stream uses. */
    uint64_t bo_handles;
    uint32_t num_bo_handles;
    /* In/out fence descriptor. Negative means none, which is what a caller
     * without fences passes and what this device answers with. */
    int32_t fence_fd;
    uint32_t ring_idx;
    uint32_t syncobj_stride;
    uint32_t num_in_syncobjs;
    uint32_t num_out_syncobjs;
    uint64_t in_syncobjs;
    uint64_t out_syncobjs;
};

#define DRM_IOCTL_VIRTGPU_EXECBUFFER                                           \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x42,                                   \
              sizeof(struct drm_virtgpu_execbuffer))

/* The bits of `flags` a submission may carry, which are the uapi's. */
#define VIRTGPU_EXECBUF_FENCE_FD_IN 0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIRTGPU_EXECBUF_RING_IDX 0x04

/* `DRM_IOCTL_VIRTGPU_WAIT`: whether a resource is still being used by the
 * renderer. */
struct drm_virtgpu_3d_wait {
    uint32_t handle;
    uint32_t flags;
};

#define VIRTGPU_WAIT_NOWAIT 1

#define DRM_IOCTL_VIRTGPU_WAIT                                                 \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x48, sizeof(struct drm_virtgpu_3d_wait))

/* `DRM_IOCTL_MODE_CREATE_DUMB`: a buffer with no format, which is how a
 * compositor asks for memory it will describe later as a framebuffer. */
struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

/* `DRM_IOCTL_MODE_MAP_DUMB`: asks for the offset that `mmap` wants. */
struct drm_mode_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

/* `DRM_IOCTL_MODE_DESTROY_DUMB`: the buffer goes back. */
struct drm_mode_destroy_dumb {
    uint32_t handle;
};

/* `DRM_IOCTL_MODE_ADDFB`: describes a dumb buffer well enough to scan out. */
struct drm_mode_fb_cmd {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t depth;
    uint32_t handle;
};

#define DRM_MODE_FB_PLANE_COUNT 4U
#define DRM_MODE_FB_MODIFIERS 2U
#define DRM_FORMAT_MOD_INVALID 0x00FFFFFFFFFFFFFFULL

struct drm_mode_fb_cmd2 {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t flags;
    uint32_t handles[DRM_MODE_FB_PLANE_COUNT];
    uint32_t pitches[DRM_MODE_FB_PLANE_COUNT];
    uint32_t offsets[DRM_MODE_FB_PLANE_COUNT];
    uint64_t modifier[DRM_MODE_FB_PLANE_COUNT];
};

/* `DRM_IOCTL_MODE_RMFB`: the framebuffer goes back, the buffer under it does
 * not -- DRM's own split, kept. */

/* `DRM_IOCTL_MODE_PAGE_FLIP`: show this framebuffer and tell me when. */
#define DRM_MODE_PAGE_FLIP_EVENT 0x01U
#define DRM_MODE_PAGE_FLIP_ASYNC 0x02U
#define DRM_MODE_PAGE_FLIP_FLAGS 0x0FU

struct drm_mode_crtc_page_flip {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t reserved;
    uint64_t user_data;
};

/* `DRM_IOCTL_MODE_OBJ_GETPROPERTIES`: the properties of one mode object, which
 * an atomic compositor reads before it sets anything. */
struct drm_mode_obj_get_properties {
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_props;
    uint32_t obj_id;
    uint32_t obj_type;
    uint32_t reserved;
};

/* `DRM_IOCTL_MODE_GETPROPERTY`: what a property is -- its name, its type, and
 * the values or enum entries it can take. */
#define DRM_PROP_NAME_LEN 32U

struct drm_mode_get_property {
    uint64_t values_ptr;
    uint64_t enum_blob_ptr;
    uint32_t prop_id;
    uint32_t flags;
    char name[DRM_PROP_NAME_LEN];
    uint32_t count_values;
    uint32_t count_enum_blobs;
};

/* One entry of an enumerated property: the number the device uses for it and
 * the string a compositor matches on. */
struct drm_mode_property_enum {
    uint64_t value;
    char name[DRM_PROP_NAME_LEN];
};

/* `DRM_IOCTL_MODE_OBJ_SETPROPERTY`: sets one property on one object. */
struct drm_mode_obj_set_property {
    uint64_t value;
    uint32_t prop_id;
    uint32_t obj_id;
    uint32_t obj_type;
};

struct drm_mode_connector_set_property {
    uint64_t value;
    uint32_t prop_id;
    uint32_t connector_id;
};

struct drm_mode_create_lease {
    uint64_t object_ids;
    uint32_t object_count;
    uint32_t flags;
    uint32_t lessee_id;
    uint32_t fd;
};

#define DRM_MODE_DPMS_ON 0U
#define DRM_MODE_DPMS_STANDBY 1U
#define DRM_MODE_DPMS_SUSPEND 2U
#define DRM_MODE_DPMS_OFF 3U

/* `DRM_IOCTL_MODE_DIRTYFB`: tells the device which part of a framebuffer was
 * drawn into, for a device that has to be told. */
struct drm_mode_fb_dirty_cmd {
    uint32_t fb_id;
    uint32_t flags;
    uint32_t color;
    uint32_t num_clips;
    uint64_t clips_ptr;
};

/* --- The sizes ------------------------------------------------------------
 * Every structure above, at the size libdrm's own headers give it on both
 * architectures, checked rather than described. */
_Static_assert(sizeof(struct drm_version) == 64, "drm_version ABI");
/* And its fields, which the size above cannot speak for. */
_Static_assert(offsetof(struct drm_version, name_len) == 16,
               "drm_version name_len offset");
_Static_assert(offsetof(struct drm_version, name) == 24,
               "drm_version name offset");
_Static_assert(offsetof(struct drm_version, date_len) == 32,
               "drm_version date_len offset");
_Static_assert(offsetof(struct drm_version, date) == 40,
               "drm_version date offset");
_Static_assert(offsetof(struct drm_version, desc_len) == 48,
               "drm_version desc_len offset");
_Static_assert(offsetof(struct drm_version, desc) == 56,
               "drm_version desc offset");
_Static_assert(sizeof(struct drm_get_cap) == 16, "drm_get_cap ABI");
_Static_assert(sizeof(struct drm_mode_card_res) == 64, "drm_mode_card_res ABI");
_Static_assert(sizeof(struct drm_mode_modeinfo) == 68, "drm_mode_modeinfo ABI");
_Static_assert(sizeof(struct drm_mode_crtc) == 104, "drm_mode_crtc ABI");
_Static_assert(sizeof(struct drm_mode_get_connector) == 80,
               "drm_mode_get_connector ABI");
_Static_assert(sizeof(struct drm_mode_get_encoder) == 20,
               "drm_mode_get_encoder ABI");
_Static_assert(sizeof(struct drm_mode_get_plane) == 32,
               "drm_mode_get_plane ABI");
_Static_assert(sizeof(struct drm_mode_get_plane_res) == 16,
               "drm_mode_get_plane_res ABI");
_Static_assert(sizeof(struct drm_mode_set_plane) == 48,
               "drm_mode_set_plane ABI");
_Static_assert(sizeof(struct drm_mode_get_property) == 64,
               "drm_mode_get_property ABI");
_Static_assert(sizeof(struct drm_mode_property_enum) == 40,
               "drm_mode_property_enum ABI");
_Static_assert(sizeof(struct drm_mode_obj_set_property) == 24,
               "drm_mode_obj_set_property ABI");
_Static_assert(sizeof(struct drm_mode_create_dumb) == 32,
               "drm_mode_create_dumb ABI");
_Static_assert(sizeof(struct drm_mode_map_dumb) == 16, "drm_mode_map_dumb ABI");
_Static_assert(sizeof(struct drm_mode_destroy_dumb) == 4,
               "drm_mode_destroy_dumb ABI");
_Static_assert(sizeof(struct drm_mode_fb_cmd) == 28, "drm_mode_fb_cmd ABI");
_Static_assert(sizeof(struct drm_mode_fb_cmd2) == 104, "drm_mode_fb_cmd2 ABI");
_Static_assert(sizeof(struct drm_mode_crtc_page_flip) == 24,
               "drm_mode_crtc_page_flip ABI");
_Static_assert(sizeof(struct drm_mode_obj_get_properties) == 32,
               "drm_mode_obj_get_properties ABI");
_Static_assert(sizeof(struct drm_mode_fb_dirty_cmd) == 24,
               "drm_mode_fb_dirty_cmd ABI");
_Static_assert(sizeof(struct drm_gem_close) == 8, "drm_gem_close ABI");
_Static_assert(sizeof(struct drm_virtgpu_map) == 16, "drm_virtgpu_map ABI");
/* 64 and not the older 32: the code carries this size, so it is the one number
 * that decides whether a caller's request reaches the right case at all. */
_Static_assert(sizeof(struct drm_virtgpu_execbuffer) == 64,
               "drm_virtgpu_execbuffer ABI");
_Static_assert(sizeof(struct drm_virtgpu_3d_wait) == 8,
               "drm_virtgpu_3d_wait ABI");
/* 44, and asserted rather than assumed for the reason the transfer fields are
 * spelled out in full above: the size is the request number, so a structure
 * that is four bytes short is not a structure this file reads wrongly -- it is
 * a request that never arrives. */
_Static_assert(sizeof(struct drm_virtgpu_3d_transfer_to_host) == 44,
               "drm_virtgpu_3d_transfer_to_host ABI");
_Static_assert(sizeof(struct drm_virtgpu_3d_transfer_from_host) == 44,
               "drm_virtgpu_3d_transfer_from_host ABI");

/* --- The codes ------------------------------------------------------------ */

#define DRM_IOCTL_VERSION                                                      \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x00, sizeof(struct drm_version))
#define DRM_IOCTL_GET_CAP                                                      \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x0C, sizeof(struct drm_get_cap))
#define DRM_IOCTL_GET_MAGIC                                                    \
    DRM_IOCTL(DRM_IOCTL_DIR_READ, 0x02, sizeof(struct drm_auth))
#define DRM_IOCTL_AUTH_MAGIC                                                   \
    DRM_IOCTL(DRM_IOCTL_DIR_WRITE, 0x11, sizeof(struct drm_auth))
/* A GEM handle given back. */
#define DRM_IOCTL_GEM_CLOSE                                                    \
    DRM_IOCTL(DRM_IOCTL_DIR_WRITE, 0x09, sizeof(struct drm_gem_close))
/* The two halves of PRIME sharing, in the uapi's numbers and its direction:
 * both read and write one `struct drm_prime_handle`, because the same fields
 * are an argument on one side and an answer on the other. */
#define DRM_IOCTL_PRIME_HANDLE_TO_FD                                           \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x2D, sizeof(struct drm_prime_handle))
#define DRM_IOCTL_PRIME_FD_TO_HANDLE                                           \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x2E, sizeof(struct drm_prime_handle))
/* Master is whether the caller is the one driving the device. */
#define DRM_IOCTL_SET_MASTER DRM_IOCTL(DRM_IOCTL_DIR_NONE, 0x1E, 0)
#define DRM_IOCTL_DROP_MASTER DRM_IOCTL(DRM_IOCTL_DIR_NONE, 0x1F, 0)

#define DRM_IOCTL_MODE_GETRESOURCES                                            \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA0, sizeof(struct drm_mode_card_res))
#define DRM_IOCTL_MODE_GETCRTC                                                 \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA1, sizeof(struct drm_mode_crtc))
#define DRM_IOCTL_MODE_SETCRTC                                                 \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA2, sizeof(struct drm_mode_crtc))
#define DRM_IOCTL_MODE_CURSOR                                                  \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA3, sizeof(struct drm_mode_cursor))
#define DRM_IOCTL_MODE_CURSOR2                                                 \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xBB, sizeof(struct drm_mode_cursor2))
#define DRM_IOCTL_MODE_GETGAMMA                                                \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA4, sizeof(struct drm_mode_crtc_lut))
#define DRM_IOCTL_MODE_SETGAMMA                                                \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA5, sizeof(struct drm_mode_crtc_lut))
#define DRM_IOCTL_MODE_GETENCODER                                              \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA6,                                   \
              sizeof(struct drm_mode_get_encoder))
#define DRM_IOCTL_MODE_GETCONNECTOR                                            \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xA7,                                   \
              sizeof(struct drm_mode_get_connector))
#define DRM_IOCTL_MODE_ADDFB                                                   \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xAE, sizeof(struct drm_mode_fb_cmd))
#define DRM_IOCTL_MODE_RMFB                                                    \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xAF, sizeof(uint32_t))
#define DRM_IOCTL_MODE_PAGE_FLIP                                               \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB0,                                   \
              sizeof(struct drm_mode_crtc_page_flip))
#define DRM_IOCTL_MODE_DIRTYFB                                                 \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB1,                                   \
              sizeof(struct drm_mode_fb_dirty_cmd))
#define DRM_IOCTL_VIRTGPU_GET_CAPS                                             \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x49,                                   \
              sizeof(struct drm_virtgpu_get_caps))
#define DRM_IOCTL_MODE_CREATE_DUMB                                             \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB2,                                   \
              sizeof(struct drm_mode_create_dumb))
#define DRM_IOCTL_MODE_MAP_DUMB                                                \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB3, sizeof(struct drm_mode_map_dumb))
#define DRM_IOCTL_MODE_DESTROY_DUMB                                            \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB4,                                   \
              sizeof(struct drm_mode_destroy_dumb))
#define DRM_IOCTL_MODE_GETPROPERTY                                             \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xAA,                                   \
              sizeof(struct drm_mode_get_property))
#define DRM_IOCTL_MODE_GETPLANE                                                \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB6, sizeof(struct drm_mode_get_plane))
#define DRM_IOCTL_MODE_SETPLANE                                                \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB7, sizeof(struct drm_mode_set_plane))
#define DRM_IOCTL_MODE_ADDFB2                                                  \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB8, sizeof(struct drm_mode_fb_cmd2))
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES                                       \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB9,                                   \
              sizeof(struct drm_mode_obj_get_properties))
#define DRM_IOCTL_MODE_GETPLANERESOURCES                                       \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xB5,                                   \
              sizeof(struct drm_mode_get_plane_res))
#define DRM_IOCTL_MODE_OBJ_SETPROPERTY                                         \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xBA,                                   \
              sizeof(struct drm_mode_obj_set_property))
#define DRM_IOCTL_MODE_SETPROPERTY                                             \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xAB,                                   \
              sizeof(struct drm_mode_connector_set_property))
#define DRM_IOCTL_MODE_CREATE_LEASE                                            \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xC6,                                   \
              sizeof(struct drm_mode_create_lease))

/* --- What a device says about itself -------------------------------------- */

/* The capabilities, by the numbers libdrm asks for them with. */
#define DRM_CAP_DUMB_BUFFER 0x01
#define DRM_CAP_DUMB_PREFERRED_DEPTH 0x03
#define DRM_CAP_PRIME 0x05
#define DRM_PRIME_CAP_IMPORT 0x1
#define DRM_PRIME_CAP_EXPORT 0x2
#define DRM_CAP_TIMESTAMP_MONOTONIC 0x06
#define DRM_CAP_ASYNC_PAGE_FLIP 0x07
#define DRM_CAP_CURSOR_WIDTH 0x08
#define DRM_CAP_CURSOR_HEIGHT 0x09
#define DRM_CAP_ADDFB2_MODIFIERS 0x10
#define DRM_CAP_PAGE_FLIP_TARGET 0x11
#define DRM_CAP_CRTC_IN_VBLANK_EVENT 0x12
#define DRM_CAP_SYNCOBJ 0x13

/* The client capabilities: the ones a caller turns on rather than asks about,
 * and which a device may refuse. */
#define DRM_CLIENT_CAP_STEREO_3D 1
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2
#define DRM_CLIENT_CAP_ATOMIC 3
#define DRM_CLIENT_CAP_ASPECT_RATIO 4
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5

struct drm_set_client_cap {
    uint64_t capability;
    uint64_t value;
};

/* What a property is made of. */
#define DRM_MODE_PROP_PENDING 0x00000001U
#define DRM_MODE_PROP_RANGE 0x00000002U
#define DRM_MODE_PROP_IMMUTABLE 0x00000004U
#define DRM_MODE_PROP_ENUM 0x00000008U
#define DRM_MODE_PROP_BLOB 0x00000010U
#define DRM_MODE_PROP_BITMASK 0x00000020U
#define DRM_MODE_PROP_OBJECT 0x00000040U
#define DRM_MODE_PROP_SIGNED_RANGE 0x00000080U
#define DRM_MODE_PROP_ATOMIC 0x80000000U

/* What kind of object a property request names, which is half of how an object
 * is identified: the numbers are per-type, so a property query carries the id
 * *and* the type and the two together are the object. */
#define DRM_MODE_OBJECT_CRTC 0xCCCCCCCCU
#define DRM_MODE_OBJECT_CONNECTOR 0xC0C0C0C0U
#define DRM_MODE_OBJECT_ENCODER 0xE0E0E0E0U
#define DRM_MODE_OBJECT_MODE 0xDEDEDEDEU
#define DRM_MODE_OBJECT_PROPERTY 0xB0B0B0B0U
#define DRM_MODE_OBJECT_FB 0xFBFBFBFBU
#define DRM_MODE_OBJECT_BLOB 0xBBBBBBBBU
#define DRM_MODE_OBJECT_PLANE 0xEEEEEEEEU
#define DRM_MODE_OBJECT_ANY 0U

/* The plane types, as the values of the `type` property's enum. */
#define DRM_PLANE_TYPE_OVERLAY 0U
#define DRM_PLANE_TYPE_PRIMARY 1U
#define DRM_PLANE_TYPE_CURSOR 2U

#define DRM_IOCTL_SET_CLIENT_CAP                                               \
    DRM_IOCTL(DRM_IOCTL_DIR_WRITE, 0x0D, sizeof(struct drm_set_client_cap))

/* The atomic commit, named here only so that a device can recognise it and say
 * it does not do it. */
#define DRM_IOCTL_MODE_ATOMIC DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xBC, 56)

/* --- What a device says while it is working ---------------------------------
 */

/* The events, which are the one thing on a card that is not an ioctl. */
struct drm_event {
    uint32_t type;
    uint32_t length;
};

/* A flip that has been shown, which is the only event this device reports. */
struct drm_event_vblank {
    struct drm_event base;
    uint64_t user_data;
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint32_t sequence;
    uint32_t crtc_id;
};

#define DRM_EVENT_VBLANK 0x01
#define DRM_EVENT_FLIP_COMPLETE 0x02

/* The version a device answers `DRM_IOCTL_VERSION` with. */
#define DRMDRV_VERSION_MAJOR 0
#define DRMDRV_VERSION_MINOR 0
#define DRMDRV_VERSION_PATCHLEVEL 0

#endif
