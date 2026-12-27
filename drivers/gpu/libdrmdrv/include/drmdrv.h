#ifndef DRMDRV_H
#define DRMDRV_H

#include <aether/hashmap.h>
#include <aether/display.h>
#include <aether/ipc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

/* The Direct Rendering Manager, in the shape the rest of the graphics world
 * asks for it. */

/* How many of each object a device may have. */
#define DRMDRV_CRTC_LIMIT 4U
#define DRMDRV_CONNECTOR_LIMIT 4U
#define DRMDRV_ENCODER_LIMIT 4U
/* Flips that have happened and not yet been read. */
#define DRMDRV_EVENT_LIMIT 32U

/* DRM mode object IDs share one namespace. */
#define DRMDRV_CRTC_ID 1U
#define DRMDRV_CONNECTOR_ID 2U
#define DRMDRV_ENCODER_ID 3U
#define DRMDRV_PLANE_ID 4U
#define DRMDRV_PROPERTY_TYPE_ID 5U
#define DRMDRV_PROPERTY_DPMS_ID 6U
#define DRMDRV_FIRST_FRAMEBUFFER_ID 7U

/* What kind of connector and encoder those two name, and whether anything is
 * plugged into one. */

/* A buffer the device can scan out, as the compositor names it. */
struct drmdrv_buffer {
    uint64_t mmap_offset;
    struct drmdrv_buffer *next;
    struct drmdrv_buffer *previous;
    bool used;
    bool handle_open;
    size_t framebuffer_references;
    uint32_t handle;
    uint32_t framebuffer;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t depth;
    uint32_t bits;
    uint64_t size;
    aether_handle_t memory;
    /* Where that memory is mapped in the program that called. */
    uintptr_t address;
    /* The display server's name for the same memory, which is what a present
     * is asked in terms of. */
    uint32_t identifier;
    /* The renderer's name for the same memory again, once a resource has been
     * made of it. */
    uint32_t resource;
};

/* A flip that has finished, in the shape a reader of the card node expects. */
struct drmdrv_event {
    uint32_t type;
    uint64_t user_data;
    uint32_t sequence;
    uint32_t crtc;
    /* When the frame reached the screen, in the monotonic clock, and read off
     * the clock at the moment the flip was reported rather than when the event
     * is handed over -- which is the difference between the time the frame was
     * shown and the time the compositor got round to asking. */
    uint32_t tv_sec;
    uint32_t tv_usec;
};

/* What the machine's renderer is: the version of its description and how many
 * bytes that description is. */
struct drmdrv_renderer {
    uint32_t version;
    uint32_t bytes;
};

struct drmdrv_crtc {
    bool used;
    uint32_t id;
    uint32_t framebuffer;
    uint32_t x;
    uint32_t y;
    bool active;
};

#define DRMDRV_FOR_EACH_BUFFER(drm, buffer)                                    \
    for (struct drmdrv_buffer *buffer = (drm)->buffers; buffer != NULL;        \
         buffer = buffer->next)

struct drmdrv_framebuffer {
    struct drmdrv_framebuffer *next, *previous;
    uint32_t id;
    uint32_t width, height;
    struct drmdrv_buffer *buffer;
};

struct drmdrv {
    int (*copy_in)(void *destination, uint64_t address, size_t length);
    int (*copy_out)(uint64_t address, const void *source, size_t length);
    /* The display server this device is reached through. */
    aether_handle_t session;
    aether_handle_t queue;
    uintptr_t mapping;
    aether_handle_t endpoint;
    /* What the server says the device is, fetched the first time a caller asks
     * a question only the device can answer -- and kept, because an identity is
     * the one thing about a device that cannot change while it is open. */
    struct aether_display_identity identity;
    bool identified;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t scanouts;
    uint32_t magic;
    /* What the device was told when it was opened and what it has been asked
     * for since, which is what a client capability query answers with. */
    bool atomic;
    bool universal_planes;
    uint32_t dpms;
    struct drmdrv_crtc crtcs[DRMDRV_CRTC_LIMIT];
    struct drmdrv_buffer *buffers;
    struct uhashmap handles;
    struct uhashmap framebuffers;
    struct uhashmap native_framebuffers;
    struct drmdrv_framebuffer *registered_framebuffers;
    struct uhashmap identifiers;
    struct uhashmap resources;
    struct uhashmap pages;
    /* The buffer a command stream is copied into when it did not already live
     * in one of this device's buffers. */
    struct drmdrv_buffer scratch;
    struct drmdrv_event events[DRMDRV_EVENT_LIMIT];
    unsigned int event_head;
    unsigned int event_count;
    /* The next identifier of each kind. */
    uint32_t next_handle;
    uint64_t next_mmap_offset;
    uint32_t next_framebuffer;
    uint32_t flip_sequence;
    /* The flip that is out and the buffer it is showing, kept because the
     * answer to a present is an event about the buffer that was presented. */
    uint32_t pending_flip;
    uint32_t pending_crtc;
    uint64_t pending_user_data;
};

/* --- Opening -------------------------------------------------------------- */

/* Connects to the display server at `endpoint` and asks it what the machine
 * has. */
int drmdrv_framebuffer_add(struct drmdrv *drm, uint32_t handle,
                           uint32_t *framebuffer);
int drmdrv_framebuffer_add_view(struct drmdrv *drm, uint32_t handle,
                                uint32_t width, uint32_t height,
                                uint32_t *framebuffer);
int drmdrv_framebuffer_remove(struct drmdrv *drm, uint32_t framebuffer);

int drmdrv_open_for(struct drmdrv *drm, aether_handle_t endpoint,
                    uint64_t cookie, uint64_t program);
size_t drmdrv_pack_events(struct drmdrv *drm, void *buffer, size_t size);
int drmdrv_open(struct drmdrv *drm, aether_handle_t endpoint, uint64_t cookie);

/* Gives the connection back. */
void drmdrv_close(struct drmdrv *drm);

/* Answers a DRM ioctl, which is the whole of what a card node is for. */
int drmdrv_ioctl(struct drmdrv *drm, unsigned long request, void *argument);

/* The card node, reached by the descriptor a program opened it as. */
int drmdrv_card_connect(int descriptor, uint32_t number);
int drmdrv_card_ioctl(int descriptor, uint32_t number, unsigned long request,
                      void *argument);
int drmdrv_card_close(int descriptor);
/* A descriptor the server has just copied, told to the table so that the copy
 * names the card the original names. */
int drmdrv_card_dup(int descriptor, int copy);

/* The same question asked of a card node rather than of a connection: see
 * `drmdrv_capset`. */
int drmdrv_card_capset(int descriptor, struct drmdrv_renderer *info, void *blob,
                       size_t length, size_t *written);

/* The same question asked of a card node rather than of a connection,
 * for the same reason as the call above. */
int drmdrv_card_parameter(int descriptor, uint32_t parameter, uint64_t *value);

/* `mmap` on a card node, which is the one request a card answers that is not a
 * DRM ioctl and is the reason these two are here rather than in `drmioctl.h`.
 */
/* The memory behind a buffer handle, for a caller that has a descriptor and
 * nothing else -- which is the C library, where the DRM requests arrive with
 * one. */
int drmdrv_card_buffer_memory(int descriptor, uint32_t number, uint32_t handle,
                              aether_handle_t *memory, uint64_t *size);

/* The receiving end of the same pair, found by descriptor rather than by a
 * `struct drmdrv`: `drmdrv_buffer_import` over the card a descriptor names,
 * returning the handle the caller then uses everywhere a handle is used. */
int drmdrv_card_buffer_import(int descriptor, uint32_t number,
                              aether_handle_t memory, uint64_t length,
                              uint32_t *handle);

int drmdrv_card_map(int descriptor, uint64_t offset, size_t size,
                    void **address);
bool drmdrv_card_mapped(uintptr_t address, size_t size);

/* --- The mode objects ----------------------------------------------------- */

/* The size of the screen, and the number of scanouts behind it. A caller that
 * only wants to know how big a picture to make asks this and nothing else. */
int drmdrv_screen(struct drmdrv *drm, uint32_t *width, uint32_t *height,
                  uint32_t *format, uint32_t *scanouts);

/* --- The renderer --------------------------------------------------------- */

/* Asks for the renderer's description and copies it into `blob`, which is
 * `length` bytes and may be NULL to ask only for the two numbers. */
int drmdrv_capset(struct drmdrv *drm, struct drmdrv_renderer *info, void *blob,
                  size_t length, size_t *written);

/* What the machine is, one question at a time: `parameter` is one of the
 * `AETHER_DISPLAY_PARAM_*` numbers and `value` is answered with what the server
 * says about it. */
int drmdrv_parameter(struct drmdrv *drm, uint32_t parameter, uint64_t *value);

/* --- What the device is --------------------------------------------------- */

/* What the server says this device is: its name, and where it sits if it
 * arrived on a bus. */
int drmdrv_identity(struct drmdrv *drm, struct aether_display_identity *out);

/* Make a buffer's memory into a resource a renderer can draw into. */
int drmdrv_resource(struct drmdrv *drm,
                    const struct aether_display_resource *settings,
                    uint32_t *resource);

/* Copy a box of a resource between the renderer and the memory the buffer is
 * made of, in the direction `settings->direction` names. */
int drmdrv_transfer(struct drmdrv *drm,
                    const struct aether_display_transfer *settings);

/* Run a stream of rendering commands in the renderer's context. */
int drmdrv_submit(struct drmdrv *drm,
                  const struct aether_display_submit *settings);

/* The address `mmap` should be called with to reach a buffer's memory. */
int drmdrv_map(struct drmdrv *drm, uint32_t handle, uint64_t *offset);

/* Run a command stream that lives at an address of the caller's, wherever that
 * is. */
int drmdrv_execbuffer(struct drmdrv *drm, const void *command, size_t length);

/* --- Buffers -------------------------------------------------------------- */

/* Makes a buffer the device can scan out and a framebuffer naming it, which is
 * what DRM does in two steps and what a compositor always does in that order.
 */
int drmdrv_buffer_create(struct drmdrv *drm, uint32_t width, uint32_t height,
                         uint32_t format, struct drmdrv_buffer *out,
                         void **pixels);

/* Renderer resources can have mip levels, layers or padded rows beyond the
 * base image. Allocate at least minimum_size bytes of shared backing. */
int drmdrv_buffer_create_sized(struct drmdrv *drm, uint32_t width,
                               uint32_t height, uint32_t format,
                               uint64_t minimum_size, struct drmdrv_buffer *out,
                               void **pixels);

/* Takes up a buffer another program made, from the memory it is made of. */
int drmdrv_buffer_import(struct drmdrv *drm, aether_handle_t memory,
                         uint64_t length, struct drmdrv_buffer *out);

/* The address a buffer's pixels are at, for a caller that has the name and
 * not the record. */
void *drmdrv_buffer_pixels(struct drmdrv *drm, uint32_t handle);

/* The memory a buffer is made of. */
int drmdrv_buffer_memory(struct drmdrv *drm, uint32_t handle,
                         aether_handle_t *memory, uint64_t *size);

/* Whether `address` is where this device has a buffer mapped, with at least
 * `size` bytes there. */
bool drmdrv_buffer_mapped(struct drmdrv *drm, uintptr_t address, size_t size);

/* Whether a range of addresses lies inside one of this device's buffers, and
 * where inside it. */
bool drmdrv_buffer_containing(struct drmdrv *drm, uintptr_t address,
                              size_t length, struct drmdrv_buffer **buffer,
                              size_t *offset);

int drmdrv_buffer_destroy(struct drmdrv *drm, uint32_t handle);

/* --- Modesetting ---------------------------------------------------------- */

/* Points the screen at a framebuffer, which is a full modeset: DRM would take a
 * connector, a CRTC and a mode here, and this device has exactly one of each,
 * so what is left to say is which buffer. */
int drmdrv_set_crtc(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer);
int drmdrv_set_dpms(struct drmdrv *drm, uint32_t value);

/* Hands a framebuffer to the device and asks to be told when it is being shown.
 */
int drmdrv_page_flip(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer,
                     uint64_t user_data);

/* Collects the flips the device has finished. */
unsigned int drmdrv_poll(struct drmdrv *drm);

/* Takes one event off the queue. Returns false when there is none. */
bool drmdrv_event_read(struct drmdrv *drm, struct drmdrv_event *out);

/* How many events are waiting. */
unsigned int drmdrv_event_count(struct drmdrv *drm);

/* Waits for the device to say something, without taking it. */
int drmdrv_wait(struct drmdrv *drm);

/* --- The card as a descriptor the library answers for --------------------- */

/* The two calls below are what a descriptor opened from a card node answers
 * `read` and `poll` with, and they are here rather than in the port of libdrm
 * because the descriptor's meaning is this library's: it is the number a
 * program got from libseat, and what makes it a card is the connection this
 * library made when the program first asked the card something. */
int drmdrv_card_pending(int descriptor, bool *pending);
int drmdrv_card_read(int descriptor, void *buffer, size_t size, bool wait,
                     size_t *actual);

#endif
