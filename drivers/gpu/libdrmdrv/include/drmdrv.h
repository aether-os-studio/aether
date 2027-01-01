#ifndef DRMDRV_H
#define DRMDRV_H

#include <aether/hashmap.h>
#include <aether/display.h>
#include <aether/ipc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The Direct Rendering Manager, in the shape the rest of the graphics world
 * asks for it. */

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
    int status;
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
    uint32_t id;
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
    /* The device implements its own driver-private DRM requests. */
    int (*driver_ioctl)(struct drmdrv *, unsigned long, void *);
    int (*copy_in)(void *destination, uint64_t address, size_t length);
    int (*copy_out)(uint64_t address, const void *source, size_t length);
    /* The display server this device is reached through. */
    aether_handle_t session;
    aether_handle_t command_channel;
    uint64_t queued, completed;
    aether_handle_t queue;
    uintptr_t mapping;
    aether_handle_t endpoint;
    /* What the server says the device is, fetched the first time a caller asks
     * a question only the device can answer -- and kept, because an identity is
     * the one thing about a device that cannot change while it is open. */
    struct aether_display_identity identity;
    bool identified;
    bool staged_scanout, boot_framebuffer;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t scanouts;
    uint32_t max_stream_bytes;
    uint32_t magic;
    /* What the device was told when it was opened and what it has been asked
     * for since, which is what a client capability query answers with. */
    bool atomic;
    bool universal_planes;
    uint32_t dpms;
    struct drmdrv_crtc *crtcs;
    size_t crtc_count;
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
    struct drmdrv_event *events;
    size_t event_capacity;
    size_t event_head;
    size_t event_count;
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
    struct aether_display_progress *progress;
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
                    uint64_t cookie, uint64_t program, uint32_t role);
size_t drmdrv_pack_events(struct drmdrv *drm, void *buffer, size_t size);
int drmdrv_open(struct drmdrv *drm, aether_handle_t endpoint, uint64_t cookie);

/* Gives the connection back. */
void drmdrv_close(struct drmdrv *drm);

/* Answers a DRM ioctl, which is the whole of what a card node is for. */
struct drmdrv_buffer *drmdrv_buffer_lookup(struct drmdrv *drm, uint32_t handle);
int drmdrv_copy_element(struct drmdrv *drm, uint64_t address, size_t index,
                        const void *value, size_t size);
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
int drmdrv_card_capset(int descriptor, uint32_t selector,
                       struct drmdrv_renderer *info, void *blob, size_t length,
                       size_t *written);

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

int drmdrv_select_renderer(struct drmdrv *drm, uint32_t selector);

struct drmdrv_allocation {
    uint32_t resource;
    void *mapping;
    size_t size;
};
int drmdrv_allocate(struct drmdrv *drm,
                    const struct aether_display_allocation *settings,
                    struct drmdrv_allocation *out);
int drmdrv_release(struct drmdrv *drm, struct drmdrv_allocation *allocation);

/* Selector zero asks for the device default. */
/* Asks for the renderer's description and copies it into `blob`, which is
 * `length` bytes and may be NULL to ask only for the two numbers. */
int drmdrv_capset(struct drmdrv *drm, uint32_t selector,
                  struct drmdrv_renderer *info, void *blob, size_t length,
                  size_t *written);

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
int drmdrv_wait_sequence(struct drmdrv *drm, uint64_t sequence,
                         uint64_t timeout);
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

/* Hold the GPU backing of a linear image without creating a second render
 * context. The producer keeps the image immutable until the consumer releases
 * it. Acquire makes its pixels visible to an existing CPU mapping. */
struct drmdrv_image;
struct drmdrv_image_info {
    uint32_t width, height, stride;
};
struct drmdrv_image *drmdrv_image_open(aether_handle_t memory, size_t length,
                                       struct drmdrv_image_info *info);
int drmdrv_image_acquire(struct drmdrv_image *image);
void drmdrv_image_close(struct drmdrv_image *image);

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
/* Release the firmware framebuffer after a native output is enabled. */
int drmdrv_retire_boot_framebuffer(struct drmdrv *drm);

struct drmdrv_rect {
    uint32_t x, y, width, height;
};

/* Damage is optional and relative to the currently displayed framebuffer.
 * A different framebuffer always requires a full scanout. */
int drmdrv_page_flip(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer,
                     const struct drmdrv_rect *damage, uint64_t user_data);
/* Collects the flips the device has finished. */
size_t drmdrv_poll(struct drmdrv *drm);

/* Takes one event off the queue. Returns false when there is none. */
bool drmdrv_event_read(struct drmdrv *drm, struct drmdrv_event *out);

/* How many events are waiting. */
size_t drmdrv_event_count(struct drmdrv *drm);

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
