#ifndef AETHER_GPU_H
#define AETHER_GPU_H

#include <virtio/transport.h>

/* The virtio device id a GPU is. */
#define VIRTIO_GPU_DEVICE_ID 16U

/* How many commands may be in flight at once, and how big the rings the device
 * and the driver share are. */
#define VIRTIO_GPU_SLOTS 8U
#define VIRTIO_GPU_QUEUE_SIZE 16U

/* The room for one command and its response. */
#define VIRTIO_GPU_COMMAND_CAPACITY 393216U
#define VIRTIO_GPU_2D_COMMAND_CAPACITY 8192U
#define VIRTIO_GPU_RESPONSE_CAPACITY 4096U

/* How many stretches of memory one resource's backing may be told about. */
#define VIRTIO_GPU_BACKING_ENTRIES 256U

/* What a command is, and what comes back. */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO 0x0100U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D 0x0101U
#define VIRTIO_GPU_CMD_RESOURCE_UNREF 0x0102U
#define VIRTIO_GPU_CMD_SET_SCANOUT 0x0103U
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH 0x0104U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D 0x0105U
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING 0x0107U
/* What a rendering client asks the device before it can say anything else. */
#define VIRTIO_GPU_CMD_GET_CAPSET_INFO 0x0108U
#define VIRTIO_GPU_CMD_GET_CAPSET 0x0109U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB 0x010cU
#define VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB 0x0208U
#define VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB 0x0209U
#define VIRTIO_GPU_RESP_OK_MAP_INFO 0x1106U
#define VIRTIO_GPU_SHM_ID_HOST_VISIBLE 1U
#define VIRTIO_GPU_BLOB_MEM_HOST3D 2U
#define VIRTIO_GPU_MAP_CACHE_MASK 0x0fU
#define VIRTIO_GPU_MAP_CACHE_CACHED 1U
#define VIRTIO_GPU_MAP_CACHE_UNCACHED 2U
#define VIRTIO_GPU_MAP_CACHE_WC 3U

#define VIRTIO_GPU_CMD_CTX_CREATE 0x0200U
#define VIRTIO_GPU_CMD_CTX_DESTROY 0x0201U
#define VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE 0x0202U
#define VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE 0x0203U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_3D 0x0204U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D 0x0205U
#define VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D 0x0206U
#define VIRTIO_GPU_CMD_SUBMIT_3D 0x0207U

#define VIRTIO_GPU_RESP_OK_NODATA 0x1100U
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101U
#define VIRTIO_GPU_RESP_OK_CAPSET_INFO 0x1102U
#define VIRTIO_GPU_RESP_OK_CAPSET 0x1103U
#define VIRTIO_GPU_RESP_ERR_UNSPEC 0x1200U
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY 0x1201U
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID 0x1202U
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203U
#define VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID 0x1204U
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER 0x1205U

/* The feature bits this driver understands. */
#define VIRTIO_GPU_F_VIRGL 0U
#define VIRTIO_GPU_F_EDID 1U
#define VIRTIO_GPU_F_RESOURCE_UUID 2U
#define VIRTIO_GPU_F_RESOURCE_BLOB 3U
#define VIRTIO_GPU_F_CONTEXT_INIT 4U

/* Pixel formats, by the numbers the protocol gives them. */
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1U
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM 3U
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM 4U
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM 67U
#define VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM 68U
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM 134U

#define VIRTIO_GPU_SCANOUT_LIMIT 16U

/* Which renderer a capset describes. */
#define VIRTIO_GPU_CAPSET_VIRGL 1U
#define VIRTIO_GPU_CAPSET_VIRGL2 2U
#define VIRTIO_GPU_CAPSET_VENUS 4U
#define VIRTIO_GPU_FLAG_INFO_RING_IDX 2U

#define VIRTIO_GPU_FLAG_FENCE 1U

struct virtio_gpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t context;
    uint8_t ring_idx;
    uint8_t padding[3];
};

struct virtio_gpu_create_blob {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource, memory, flags, entries;
    uint64_t token, size;
};
struct virtio_gpu_map_blob {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource, padding;
    uint64_t offset;
};

struct virtio_gpu_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct virtio_gpu_resource_create_2d {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource;
    uint32_t format;
    uint32_t width;
    uint32_t height;
};

struct virtio_gpu_resource_unref {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource;
    uint32_t padding;
};

/* One range of guest memory the device may read a resource out of. */
struct virtio_gpu_memory_entry {
    uint64_t address;
    uint32_t length;
    uint32_t padding;
};

struct virtio_gpu_resource_attach_backing {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource;
    uint32_t entries;
};

struct virtio_gpu_resource_detach_backing {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource;
    uint32_t padding;
};

struct virtio_gpu_set_scanout {
    struct virtio_gpu_ctrl_hdr header;
    struct virtio_gpu_rect rect;
    uint32_t scanout;
    uint32_t resource;
};

struct virtio_gpu_transfer_to_host_2d {
    struct virtio_gpu_ctrl_hdr header;
    struct virtio_gpu_rect rect;
    uint64_t offset;
    uint32_t resource;
    uint32_t padding;
};

struct virtio_gpu_resource_flush {
    struct virtio_gpu_ctrl_hdr header;
    struct virtio_gpu_rect rect;
    uint32_t resource;
    uint32_t padding;
};

struct virtio_gpu_display_one {
    struct virtio_gpu_rect rect;
    uint32_t enabled;
    uint32_t flags;
};

struct virtio_gpu_resp_display_info {
    struct virtio_gpu_ctrl_hdr header;
    struct virtio_gpu_display_one modes[VIRTIO_GPU_SCANOUT_LIMIT];
};

/* The two capset commands and the answer to the first. */
struct virtio_gpu_get_capset_info {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t capset_index;
    uint32_t padding;
};

struct virtio_gpu_resp_capset_info {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
};

struct virtio_gpu_get_capset {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t capset_id;
    uint32_t capset_version;
};

/* What a 3D resource is made of, in the renderer's own terms. */
/* How a command in a virgl stream is encoded. */
#define VIRGL_CCMD_NOP 0U
#define VIRGL_OBJECT_NULL 0U
#define VIRGL_CMD0(cmd, obj, len)                                              \
    ((uint32_t)(cmd) | ((uint32_t)(obj) << 8) | ((uint32_t)(len) << 16))

#define VIRGL_TARGET_2D 2U
#define VIRGL_BIND_DEPTH_STENCIL (1U << 0)
#define VIRGL_BIND_RENDER_TARGET (1U << 1)
#define VIRGL_BIND_SAMPLER_VIEW (1U << 3)
#define VIRGL_BIND_VERTEX_BUFFER (1U << 4)
#define VIRGL_BIND_INDEX_BUFFER (1U << 5)
#define VIRGL_BIND_CONSTANT_BUFFER (1U << 6)

/* 3D: a context is the device's name for one rendering client, and every
 * command a client submits names it so the device knows whose objects the
 * command stream is talking about. */
struct virtio_gpu_context_create {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t nlen;
    uint32_t context_init;
    char name[64];
};

/* Giving a context back, which takes everything made in it with it. */
struct virtio_gpu_context_destroy {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t padding;
    uint32_t padding2;
};

struct virtio_gpu_context_resource {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource;
    uint32_t padding;
};

struct virtio_gpu_resource_create_3d {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t resource;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t samples;
    uint32_t flags;
    uint32_t padding;
};

struct virtio_gpu_box {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct virtio_gpu_transfer_host_3d {
    struct virtio_gpu_ctrl_hdr header;
    struct virtio_gpu_box box;
    uint64_t offset;
    uint32_t resource;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
};

struct virtio_gpu_cmd_submit {
    struct virtio_gpu_ctrl_hdr header;
    uint32_t size;
    uint32_t padding;
};

/* A driver's view of the device. */
struct virtio_gpu_request {
    bool active;
    aether_handle_t memory;
    uint32_t type;
    uint32_t length;
    int64_t deadline;
    void *context;
    void (*complete)(void *context, int result, const void *response,
                     uint32_t length);
};

struct virtio_gpu {
    struct virtio_transport transport;
    aether_handle_t dma;
    uintptr_t mapping;
    uint64_t physical;
    uint32_t scanouts;
    uint32_t capsets;
    uint32_t command_capacity;
    int64_t next_config_check;
    uint16_t available;
    uint16_t used;
    bool virgl, blobs, context_init;
    bool indirect;
    bool failed;
    struct virtio_gpu_request requests[VIRTIO_GPU_SLOTS];
};

/* Brings the device up: negotiates features, maps the DMA pool and enables the
 * control queue. */
int virtio_gpu_start(struct virtio_gpu *gpu);

/* Submits one command and calls `complete` when the device has answered. */
int virtio_gpu_submit(struct virtio_gpu *gpu,
                      void (*complete)(void *context, int result,
                                       const void *response, uint32_t length),
                      void *context, const void *command, uint32_t length,
                      uint32_t type);
int virtio_gpu_poll(struct virtio_gpu *gpu);
/* Payload memory stays pinned until the device returns the descriptor. */
int virtio_gpu_submit_memory(struct virtio_gpu *gpu,
                             void (*complete)(void *, int, const void *,
                                              uint32_t),
                             void *context, const void *command,
                             uint32_t length, aether_handle_t memory,
                             uint64_t offset, uint32_t payload, uint32_t type);
void virtio_gpu_stop(struct virtio_gpu *gpu);

/* The device-visible address of a range inside the DMA pool, which is what a
 * memory entry has to carry. */
uint64_t virtio_gpu_address(const struct virtio_gpu *gpu, uint64_t offset);

#endif
