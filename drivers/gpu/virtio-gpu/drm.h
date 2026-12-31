#pragma once
#include <drmdrv.h>
#include <drmioctl.h>

int virtgpu_drm_ioctl(struct drmdrv *drm, unsigned long request,
                      void *argument);

/* The renderer's names for the two formats a resource can be made of, which are
 * the device's numbers and not the fourcc the rest of this file uses. */
#ifndef VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1U
#endif
#ifndef VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM 3U
#endif
#ifndef VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U
#endif
/* Three more of the device's, and they are here for a different reason than the
 * three above: those are formats a screen's buffer is made of and these are
 * formats a renderer's textures are. */
#ifndef VIRTIO_GPU_FORMAT_R8_UNORM
#define VIRTIO_GPU_FORMAT_R8_UNORM 64U
#endif
#ifndef VIRTIO_GPU_FORMAT_R32G32B32A32_FLOAT
#define VIRTIO_GPU_FORMAT_R32G32B32A32_FLOAT 31U
#endif
#ifndef VIRTIO_GPU_FORMAT_R32G32B32A32_UINT
#define VIRTIO_GPU_FORMAT_R32G32B32A32_UINT 200U
#endif
#ifndef VIRTIO_GPU_FORMAT_A8_UNORM
#define VIRTIO_GPU_FORMAT_A8_UNORM 10U
#endif
#ifndef VIRTIO_GPU_FORMAT_R8_UINT
#define VIRTIO_GPU_FORMAT_R8_UINT 177U
#endif
#ifndef VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM 67U
#endif
#ifndef VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM
#define VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM 68U
#endif
/* The rest of the four-byte formats, which are here because a client's window
 * is a texture like any other and the format it asks for is the one its
 * *compositor* offered it. */
#ifndef VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM 4U
#endif
#ifndef VIRTIO_GPU_FORMAT_R10G10B10A2_UNORM
#define VIRTIO_GPU_FORMAT_R10G10B10A2_UNORM 8U
#endif
#ifndef VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM
#define VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM 121U
#endif
#ifndef VIRTIO_GPU_FORMAT_B10G10R10A2_UNORM
#define VIRTIO_GPU_FORMAT_B10G10R10A2_UNORM 131U
#endif
#ifndef VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM 134U
#endif
#ifndef VIRTIO_GPU_FORMAT_R8G8B8X8_SRGB
#define VIRTIO_GPU_FORMAT_R8G8B8X8_SRGB 230U
#endif
#ifndef VIRTIO_GPU_FORMAT_B10G10R10X2_UNORM
#define VIRTIO_GPU_FORMAT_B10G10R10X2_UNORM 233U
#endif
#ifndef VIRTIO_GPU_FORMAT_R10G10B10X2_UNORM
#define VIRTIO_GPU_FORMAT_R10G10B10X2_UNORM 308U
#endif
/* The formats narrower than a pixel of a screen's buffer, which are the ones a
 * renderer asks for and a screen does not. */
#ifndef VIRTIO_GPU_FORMAT_B5G6R5_UNORM
#define VIRTIO_GPU_FORMAT_B5G6R5_UNORM 7U
#endif
#ifndef VIRTIO_GPU_FORMAT_B5G5R5A1_UNORM
#define VIRTIO_GPU_FORMAT_B5G5R5A1_UNORM 5U
#endif
#ifndef VIRTIO_GPU_FORMAT_B4G4R4A4_UNORM
#define VIRTIO_GPU_FORMAT_B4G4R4A4_UNORM 6U
#endif
#ifndef VIRTIO_GPU_FORMAT_R16_UNORM
#define VIRTIO_GPU_FORMAT_R16_UNORM 48U
#endif
#ifndef VIRTIO_GPU_FORMAT_B5G5R5X1_UNORM
#define VIRTIO_GPU_FORMAT_B5G5R5X1_UNORM 122U
#endif
#ifndef VIRTIO_GPU_FORMAT_B4G4R4X4_UNORM
#define VIRTIO_GPU_FORMAT_B4G4R4X4_UNORM 135U
#endif
#ifndef VIRTIO_GPU_FORMAT_Z16_UNORM
#define VIRTIO_GPU_FORMAT_Z16_UNORM 16U
#endif
#ifndef VIRTIO_GPU_FORMAT_Z32_FLOAT
#define VIRTIO_GPU_FORMAT_Z32_FLOAT 18U
#endif
#ifndef VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT
#define VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT 19U
#endif
#ifndef VIRTIO_GPU_FORMAT_S8_UINT_Z24_UNORM
#define VIRTIO_GPU_FORMAT_S8_UINT_Z24_UNORM 20U
#endif
#ifndef VIRTIO_GPU_FORMAT_Z24X8_UNORM
#define VIRTIO_GPU_FORMAT_Z24X8_UNORM 21U
#endif
#ifndef VIRTIO_GPU_FORMAT_S8_UINT
#define VIRTIO_GPU_FORMAT_S8_UINT 23U
#endif
#ifndef VIRTIO_GPU_FORMAT_Z16_UNORM_S8_UINT
#define VIRTIO_GPU_FORMAT_Z16_UNORM_S8_UINT 328U
#endif
#ifndef VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT_AS_R8G8B8A8
#define VIRTIO_GPU_FORMAT_Z24_UNORM_S8_UINT_AS_R8G8B8A8 329U
#endif

/* What a resource is to be sampled as and which ways it will be used, in the
 * renderer's own numbers. */
#ifndef VIRGL_TARGET_2D
#define VIRGL_TARGET_2D 2U
#endif
#ifndef VIRGL_BIND_RENDER_TARGET
#define VIRGL_BIND_RENDER_TARGET (1U << 1)
#endif
#ifndef VIRGL_BIND_SAMPLER_VIEW
#define VIRGL_BIND_SAMPLER_VIEW (1U << 3)
#endif
/* The bind a buffer used as data rather than as a picture carries. */
#ifndef VIRGL_BIND_VERTEX_BUFFER
#define VIRGL_BIND_VERTEX_BUFFER (1U << 4)
#endif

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

#define DRM_IOCTL_VIRTGPU_GET_CAPS                                             \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x49,                                   \
              sizeof(struct drm_virtgpu_get_caps))
