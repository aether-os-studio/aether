#ifndef AETHER_NVIDIA_DRM_UAPI_H
#define AETHER_NVIDIA_DRM_UAPI_H

#include <stdint.h>

/* The layouts of Linux's drm.h, drm_mode.h and nvidia-drm's ioctls, with
 * user pointers as uint64_t; the driver build is freestanding. */

#define DRM_DISPLAY_MODE_LEN 32
#define DRM_PROP_NAME_LEN 32
#define DRM_COMMAND_BASE 0x40U

#define DRM_IOC_NR(request) ((uint32_t)(request) & 0xffU)
#define DRM_IOC_TYPE(request) (((uint32_t)(request) >> 8) & 0xffU)
#define DRM_IOC_SIZE(request) (((uint32_t)(request) >> 16) & 0x3fffU)

struct drm_version {
    int32_t version_major;
    int32_t version_minor;
    int32_t version_patchlevel;
    uint64_t name_len;
    uint64_t name;
    uint64_t date_len;
    uint64_t date;
    uint64_t desc_len;
    uint64_t desc;
};

struct drm_unique {
    uint64_t unique_len;
    uint64_t unique;
};

struct drm_auth {
    uint32_t magic;
};

struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct drm_get_cap {
    uint64_t capability;
    uint64_t value;
};

struct drm_set_client_cap {
    uint64_t capability;
    uint64_t value;
};

struct drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};

struct drm_wait_vblank_request {
    uint32_t type;
    uint32_t sequence;
    uint64_t signal;
};

struct drm_wait_vblank_reply {
    uint32_t type;
    uint32_t sequence;
    int64_t tval_sec;
    int64_t tval_usec;
};

struct drm_crtc_get_sequence {
    uint32_t crtc_id;
    uint32_t active;
    uint64_t sequence;
    int64_t sequence_ns;
};

struct drm_crtc_queue_sequence {
    uint32_t crtc_id;
    uint32_t flags;
    uint64_t sequence;
    uint64_t user_data;
};

struct drm_event {
    uint32_t type;
    uint32_t length;
};

struct drm_event_vblank {
    struct drm_event base;
    uint64_t user_data;
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint32_t sequence;
    uint32_t crtc_id;
};

struct drm_event_crtc_sequence {
    struct drm_event base;
    uint64_t user_data;
    int64_t time_ns;
    uint64_t sequence;
};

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
    char name[DRM_DISPLAY_MODE_LEN];
};

struct drm_mode_card_res {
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

struct drm_mode_get_plane {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
    uint32_t count_format_types;
    uint64_t format_type_ptr;
};

struct drm_mode_get_plane_res {
    uint64_t plane_id_ptr;
    uint32_t count_planes;
};

struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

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

struct drm_mode_property_enum {
    uint64_t value;
    char name[DRM_PROP_NAME_LEN];
};

struct drm_mode_get_property {
    uint64_t values_ptr;
    uint64_t enum_blob_ptr;
    uint32_t prop_id;
    uint32_t flags;
    char name[DRM_PROP_NAME_LEN];
    uint32_t count_values;
    uint32_t count_enum_blobs;
};

struct drm_mode_connector_set_property {
    uint64_t value;
    uint32_t prop_id;
    uint32_t connector_id;
};

struct drm_mode_obj_get_properties {
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_props;
    uint32_t obj_id;
    uint32_t obj_type;
};

struct drm_mode_obj_set_property {
    uint64_t value;
    uint32_t prop_id;
    uint32_t obj_id;
    uint32_t obj_type;
};

struct drm_mode_get_blob {
    uint32_t blob_id;
    uint32_t length;
    uint64_t data;
};

struct drm_mode_fb_cmd {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t depth;
    uint32_t handle;
};

struct drm_mode_fb_cmd2 {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t flags;
    uint32_t handles[4];
    uint32_t pitches[4];
    uint32_t offsets[4];
    uint64_t modifier[4];
};

struct drm_mode_fb_dirty_cmd {
    uint32_t fb_id;
    uint32_t flags;
    uint32_t color;
    uint32_t num_clips;
    uint64_t clips_ptr;
};

struct drm_mode_cursor {
    uint32_t flags;
    uint32_t crtc_id;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t handle;
};

struct drm_mode_cursor2 {
    uint32_t flags;
    uint32_t crtc_id;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t handle;
    int32_t hot_x;
    int32_t hot_y;
};

struct drm_mode_crtc_lut {
    uint32_t crtc_id;
    uint32_t gamma_size;
    uint64_t red;
    uint64_t green;
    uint64_t blue;
};

struct drm_mode_crtc_page_flip {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t reserved;
    uint64_t user_data;
};

struct drm_mode_crtc_page_flip_target {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t sequence;
    uint64_t user_data;
};

struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

struct drm_mode_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

struct drm_mode_destroy_dumb {
    uint32_t handle;
};

struct drm_mode_atomic {
    uint32_t flags;
    uint32_t count_objs;
    uint64_t objs_ptr;
    uint64_t count_props_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint64_t reserved;
    uint64_t user_data;
};

struct drm_format_modifier_blob {
#define FORMAT_BLOB_CURRENT 1
    uint32_t version;
    uint32_t flags;
    uint32_t count_formats;
    uint32_t formats_offset;
    uint32_t count_modifiers;
    uint32_t modifiers_offset;
};

struct drm_format_modifier {
    uint64_t formats;
    uint32_t offset;
    uint32_t pad;
    uint64_t modifier;
};

struct drm_mode_create_blob {
    uint64_t data;
    uint32_t length;
    uint32_t blob_id;
};

struct drm_mode_destroy_blob {
    uint32_t blob_id;
};

struct drm_mode_closefb {
    uint32_t fb_id;
    uint32_t pad;
};

union drm_wait_vblank {
    struct drm_wait_vblank_request request;
    struct drm_wait_vblank_reply reply;
};

struct drm_set_version {
    int32_t drm_di_major;
    int32_t drm_di_minor;
    int32_t drm_dd_major;
    int32_t drm_dd_minor;
};

/* Request numbers; the size and direction bits are not checked. */
#define DRM_NR_VERSION 0x00U
#define DRM_NR_GET_UNIQUE 0x01U
#define DRM_NR_GET_MAGIC 0x02U
#define DRM_NR_SET_VERSION 0x07U
#define DRM_NR_GEM_CLOSE 0x09U
#define DRM_NR_GEM_FLINK 0x0aU
#define DRM_NR_GEM_OPEN 0x0bU
#define DRM_NR_GET_CAP 0x0cU
#define DRM_NR_SET_CLIENT_CAP 0x0dU
#define DRM_NR_AUTH_MAGIC 0x11U
#define DRM_NR_SET_MASTER 0x1eU
#define DRM_NR_DROP_MASTER 0x1fU
#define DRM_NR_PRIME_HANDLE_TO_FD 0x2dU
#define DRM_NR_PRIME_FD_TO_HANDLE 0x2eU
#define DRM_NR_WAIT_VBLANK 0x3aU
#define DRM_NR_CRTC_GET_SEQUENCE 0x3bU
#define DRM_NR_CRTC_QUEUE_SEQUENCE 0x3cU
#define DRM_NR_MODE_GETRESOURCES 0xa0U
#define DRM_NR_MODE_GETCRTC 0xa1U
#define DRM_NR_MODE_SETCRTC 0xa2U
#define DRM_NR_MODE_CURSOR 0xa3U
#define DRM_NR_MODE_GETGAMMA 0xa4U
#define DRM_NR_MODE_SETGAMMA 0xa5U
#define DRM_NR_MODE_GETENCODER 0xa6U
#define DRM_NR_MODE_GETCONNECTOR 0xa7U
#define DRM_NR_MODE_GETPROPERTY 0xaaU
#define DRM_NR_MODE_SETPROPERTY 0xabU
#define DRM_NR_MODE_GETPROPBLOB 0xacU
#define DRM_NR_MODE_GETFB 0xadU
#define DRM_NR_MODE_ADDFB 0xaeU
#define DRM_NR_MODE_RMFB 0xafU
#define DRM_NR_MODE_PAGE_FLIP 0xb0U
#define DRM_NR_MODE_DIRTYFB 0xb1U
#define DRM_NR_MODE_CREATE_DUMB 0xb2U
#define DRM_NR_MODE_MAP_DUMB 0xb3U
#define DRM_NR_MODE_DESTROY_DUMB 0xb4U
#define DRM_NR_MODE_GETPLANERESOURCES 0xb5U
#define DRM_NR_MODE_GETPLANE 0xb6U
#define DRM_NR_MODE_SETPLANE 0xb7U
#define DRM_NR_MODE_ADDFB2 0xb8U
#define DRM_NR_MODE_OBJ_GETPROPERTIES 0xb9U
#define DRM_NR_MODE_OBJ_SETPROPERTY 0xbaU
#define DRM_NR_MODE_CURSOR2 0xbbU
#define DRM_NR_MODE_ATOMIC 0xbcU
#define DRM_NR_MODE_CREATEPROPBLOB 0xbdU
#define DRM_NR_MODE_DESTROYPROPBLOB 0xbeU
#define DRM_NR_MODE_GETFB2 0xceU
#define DRM_NR_MODE_CLOSEFB 0xd0U

#define DRM_CAP_DUMB_BUFFER 0x1U
#define DRM_CAP_VBLANK_HIGH_CRTC 0x2U
#define DRM_CAP_DUMB_PREFERRED_DEPTH 0x3U
#define DRM_CAP_DUMB_PREFER_SHADOW 0x4U
#define DRM_CAP_PRIME 0x5U
#define DRM_PRIME_CAP_IMPORT 0x1U
#define DRM_PRIME_CAP_EXPORT 0x2U
#define DRM_CAP_TIMESTAMP_MONOTONIC 0x6U
#define DRM_CAP_ASYNC_PAGE_FLIP 0x7U
#define DRM_CAP_CURSOR_WIDTH 0x8U
#define DRM_CAP_CURSOR_HEIGHT 0x9U
#define DRM_CAP_ADDFB2_MODIFIERS 0x10U
#define DRM_CAP_PAGE_FLIP_TARGET 0x11U
#define DRM_CAP_CRTC_IN_VBLANK_EVENT 0x12U
#define DRM_CAP_SYNCOBJ 0x13U
#define DRM_CAP_SYNCOBJ_TIMELINE 0x14U
#define DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP 0x15U

#define DRM_CLIENT_CAP_STEREO_3D 1U
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2U
#define DRM_CLIENT_CAP_ATOMIC 3U
#define DRM_CLIENT_CAP_ASPECT_RATIO 4U
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5U
#define DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT 6U

#define _DRM_VBLANK_ABSOLUTE 0x0U
#define _DRM_VBLANK_RELATIVE 0x1U
#define _DRM_VBLANK_HIGH_CRTC_MASK 0x3eU
#define _DRM_VBLANK_HIGH_CRTC_SHIFT 1U
#define _DRM_VBLANK_EVENT 0x4000000U
#define _DRM_VBLANK_FLIP 0x8000000U
#define _DRM_VBLANK_NEXTONMISS 0x10000000U
#define _DRM_VBLANK_SECONDARY 0x20000000U
#define _DRM_VBLANK_SIGNAL 0x40000000U
#define DRM_CRTC_SEQUENCE_RELATIVE 0x1U
#define DRM_CRTC_SEQUENCE_NEXT_ON_MISS 0x2U

#define DRM_EVENT_VBLANK 0x01U
#define DRM_EVENT_FLIP_COMPLETE 0x02U
#define DRM_EVENT_CRTC_SEQUENCE 0x03U

#define DRM_MODE_TYPE_PREFERRED (1U << 3)
#define DRM_MODE_TYPE_USERDEF (1U << 5)
#define DRM_MODE_TYPE_DRIVER (1U << 6)
#define DRM_MODE_FLAG_PHSYNC (1U << 0)
#define DRM_MODE_FLAG_NHSYNC (1U << 1)
#define DRM_MODE_FLAG_PVSYNC (1U << 2)
#define DRM_MODE_FLAG_NVSYNC (1U << 3)
#define DRM_MODE_FLAG_INTERLACE (1U << 4)
#define DRM_MODE_FLAG_DBLSCAN (1U << 5)
#define DRM_MODE_FLAG_PIC_AR_MASK (0x0fU << 19)

#define DRM_MODE_DPMS_ON 0U
#define DRM_MODE_DPMS_STANDBY 1U
#define DRM_MODE_DPMS_SUSPEND 2U
#define DRM_MODE_DPMS_OFF 3U

#define DRM_MODE_CONNECTED 1U
#define DRM_MODE_DISCONNECTED 2U
#define DRM_MODE_UNKNOWNCONNECTION 3U
#define DRM_MODE_SUBPIXEL_UNKNOWN 1U

#define DRM_MODE_ENCODER_NONE 0U
#define DRM_MODE_ENCODER_DAC 1U
#define DRM_MODE_ENCODER_TMDS 2U
#define DRM_MODE_ENCODER_LVDS 3U
#define DRM_MODE_ENCODER_DSI 6U

#define DRM_MODE_CONNECTOR_Unknown 0U
#define DRM_MODE_CONNECTOR_VGA 1U
#define DRM_MODE_CONNECTOR_DVII 2U
#define DRM_MODE_CONNECTOR_DVID 3U
#define DRM_MODE_CONNECTOR_LVDS 7U
#define DRM_MODE_CONNECTOR_DisplayPort 10U
#define DRM_MODE_CONNECTOR_HDMIA 11U
#define DRM_MODE_CONNECTOR_eDP 14U
#define DRM_MODE_CONNECTOR_DSI 16U

#define DRM_MODE_PROP_RANGE 0x2U
#define DRM_MODE_PROP_IMMUTABLE 0x4U
#define DRM_MODE_PROP_ENUM 0x8U
#define DRM_MODE_PROP_BLOB 0x10U
#define DRM_MODE_PROP_BITMASK 0x20U
#define DRM_MODE_PROP_OBJECT 0x40U
#define DRM_MODE_PROP_SIGNED_RANGE 0x80U
#define DRM_MODE_PROP_ATOMIC 0x80000000U

#define DRM_MODE_OBJECT_CRTC 0xccccccccU
#define DRM_MODE_OBJECT_CONNECTOR 0xc0c0c0c0U
#define DRM_MODE_OBJECT_ENCODER 0xe0e0e0e0U
#define DRM_MODE_OBJECT_PROPERTY 0xb0b0b0b0U
#define DRM_MODE_OBJECT_FB 0xfbfbfbfbU
#define DRM_MODE_OBJECT_BLOB 0xbbbbbbbbU
#define DRM_MODE_OBJECT_PLANE 0xeeeeeeeeU
#define DRM_MODE_OBJECT_ANY 0U

#define DRM_PLANE_TYPE_OVERLAY 0U
#define DRM_PLANE_TYPE_PRIMARY 1U
#define DRM_PLANE_TYPE_CURSOR 2U

#define DRM_MODE_FB_MODIFIERS (1U << 1)
#define DRM_MODE_CURSOR_BO 0x01U
#define DRM_MODE_CURSOR_MOVE 0x02U
#define DRM_MODE_PAGE_FLIP_EVENT 0x01U
#define DRM_MODE_PAGE_FLIP_ASYNC 0x02U
#define DRM_MODE_PAGE_FLIP_TARGET_ABSOLUTE 0x4U
#define DRM_MODE_PAGE_FLIP_TARGET_RELATIVE 0x8U
#define DRM_MODE_PAGE_FLIP_FLAGS 0x0fU
#define DRM_MODE_ATOMIC_TEST_ONLY 0x0100U
#define DRM_MODE_ATOMIC_NONBLOCK 0x0200U
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400U
#define DRM_MODE_ATOMIC_FLAGS                                                  \
    (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC |                     \
     DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_NONBLOCK |                    \
     DRM_MODE_ATOMIC_ALLOW_MODESET)

#define DRM_MODE_LINK_STATUS_GOOD 0U

#define DRM_FORMAT_MOD_LINEAR UINT64_C(0)
#define DRM_FORMAT_MOD_INVALID UINT64_C(0x00ffffffffffffff)
#define DRM_FORMAT_MOD_VENDOR_NVIDIA UINT64_C(0x03)
#define DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(c, s, g, k, h)                   \
    ((DRM_FORMAT_MOD_VENDOR_NVIDIA << 56) |                                    \
     (uint64_t)(0x10U | ((h) & 0xfU) | (((k) & 0xffU) << 12) |                 \
                (((g) & 0x3U) << 20) | (((s) & 0x1U) << 22) |                  \
                (((s) & 0x6U) << 25) | (((c) & 0x7U) << 23)))

#define DRM_FOURCC(a, b, c, d)                                                 \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) |            \
     ((uint32_t)(d) << 24))

/* nvidia-drm's own requests, relative to DRM_COMMAND_BASE. */
#define DRM_NVIDIA_GET_CRTC_CRC32 0x00U
#define DRM_NVIDIA_GEM_IMPORT_NVKMS_MEMORY 0x01U
#define DRM_NVIDIA_GEM_IMPORT_USERSPACE_MEMORY 0x02U
#define DRM_NVIDIA_GET_DEV_INFO 0x03U
#define DRM_NVIDIA_FENCE_SUPPORTED 0x04U
#define DRM_NVIDIA_PRIME_FENCE_CONTEXT_CREATE 0x05U
#define DRM_NVIDIA_GEM_PRIME_FENCE_ATTACH 0x06U
#define DRM_NVIDIA_GET_CLIENT_CAPABILITY 0x08U
#define DRM_NVIDIA_GEM_EXPORT_NVKMS_MEMORY 0x09U
#define DRM_NVIDIA_GEM_MAP_OFFSET 0x0aU
#define DRM_NVIDIA_GEM_ALLOC_NVKMS_MEMORY 0x0bU
#define DRM_NVIDIA_GET_CRTC_CRC32_V2 0x0cU
#define DRM_NVIDIA_GEM_EXPORT_DMABUF_MEMORY 0x0dU
#define DRM_NVIDIA_GEM_IDENTIFY_OBJECT 0x0eU
#define DRM_NVIDIA_DMABUF_SUPPORTED 0x0fU
#define DRM_NVIDIA_GET_DPY_ID_FOR_CONNECTOR_ID 0x10U
#define DRM_NVIDIA_GET_CONNECTOR_ID_FOR_DPY_ID 0x11U
#define DRM_NVIDIA_GRANT_PERMISSIONS 0x12U
#define DRM_NVIDIA_REVOKE_PERMISSIONS 0x13U
#define DRM_NVIDIA_SEMSURF_FENCE_CTX_CREATE 0x14U
#define DRM_NVIDIA_GET_DRM_FILE_UNIQUE_ID 0x18U

struct drm_nvidia_gem_import_nvkms_memory_params {
    uint64_t mem_size;
    uint64_t nvkms_params_ptr;
    uint64_t nvkms_params_size;
    uint32_t handle;
    uint32_t __pad;
};

struct drm_nvidia_get_dev_info_params {
    uint32_t gpu_id;
    uint32_t mig_device;
    uint32_t primary_index;
    uint32_t supports_alloc;
    uint32_t generic_page_kind;
    uint32_t page_kind_generation;
    uint32_t sector_layout;
    uint32_t supports_sync_fd;
    uint32_t supports_semsurf;
};

struct drm_nvidia_get_client_capability_params {
    uint64_t capability;
    uint64_t value;
};

struct drm_nvidia_crtc_crc32 {
    uint32_t value;
    uint8_t supported;
    uint8_t __pad0;
    uint16_t __pad1;
};

struct drm_nvidia_get_crtc_crc32_v2_params {
    uint32_t crtc_id;
    struct drm_nvidia_crtc_crc32 crc32[3];
};

struct drm_nvidia_get_crtc_crc32_params {
    uint32_t crtc_id;
    uint32_t crc32;
};

struct drm_nvidia_gem_export_nvkms_memory_params {
    uint32_t handle;
    uint32_t __pad;
    uint64_t nvkms_params_ptr;
    uint64_t nvkms_params_size;
};

struct drm_nvidia_gem_map_offset_params {
    uint32_t handle;
    uint32_t __pad;
    uint64_t offset;
};

#define NV_GEM_ALLOC_NO_SCANOUT (1U << 0)

struct drm_nvidia_gem_alloc_nvkms_memory_params {
    uint32_t handle;
    uint8_t block_linear;
    uint8_t compressible;
    uint16_t __pad0;
    uint64_t memory_size;
    uint32_t flags;
    uint32_t __pad1;
};

#define NV_GEM_OBJECT_NVKMS 0U
#define NV_GEM_OBJECT_DMABUF 1U
#define NV_GEM_OBJECT_USERMEMORY 2U

struct drm_nvidia_gem_identify_object_params {
    uint32_t handle;
    uint32_t object_type;
};

struct drm_nvidia_get_dpy_id_for_connector_id_params {
    uint32_t connectorId;
    uint32_t dpyId;
};

struct drm_nvidia_get_connector_id_for_dpy_id_params {
    uint32_t dpyId;
    uint32_t connectorId;
};

struct drm_nvidia_get_drm_file_unique_id_params {
    uint64_t id;
};

#endif
