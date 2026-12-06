#ifndef DRMDRV_H
#define DRMDRV_H

#include <aether/hashmap.h>
#include <aether/display.h>
#include <aether/ipc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The renderer's names for the two formats a resource can be made of, which
 * are the device's numbers and not the fourcc the rest of this file uses.
 *
 * A caller filling `drm_virtgpu_resource_create` has to put one of these in
 * its `format` field and has no header that names them: the uapi lists the
 * field and leaves the numbers to the device, and these are the ones this
 * device offers. They are the same numbers the screen's formats are reached
 * through -- `B8G8R8A8` is the byte order `XRGB8888` names -- and the
 * translation between the two vocabularies happens inside this library, which
 * is the only place in the system where both are known.
 *
 * The guard is because the device side names these too, and a program that is
 * both a device and a client -- a test, say -- would otherwise find them
 * defined twice. */
#ifndef VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1U
#endif
#ifndef VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM 3U
#endif
#ifndef VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U
#endif
/* Three more of the device's, and they are here for a different reason than
 * the three above: those are formats a screen's buffer is made of and these
 * are formats a renderer's textures are. A renderer names a format for every
 * resource it makes -- `R8G8B8A8` for the two-dimensional textures it draws a
 * shell's furniture into, `R8` for the flat buffers it puts a command buffer's
 * data in -- and a resource it cannot make is a draw it cannot finish. */
#ifndef VIRTIO_GPU_FORMAT_R8_UNORM
#define VIRTIO_GPU_FORMAT_R8_UNORM 64U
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
 * *compositor* offered it. A compositor advertises the formats it can sample,
 * and the ten-bit ones are advertised first because they are the better
 * picture -- so a client that asks for the best config it is offered asks for
 * a ten-bit window, and one of these is what the renderer names it by.
 *
 * They are four bytes a pixel, which is the whole of what qualifies them: the
 * screen makes its buffers in the four four-byte formats below and a resource
 * over one of them is four bytes a pixel whichever name the renderer gives it.
 * The two- and three-byte formats are not here and cannot be -- the screen
 * makes no buffer that size -- and a client that picks one is refused, which
 * is the honest answer rather than a buffer whose bytes nothing agrees about.
 *
 * The numbers are the renderer's own and are not contiguous with the six
 * above: the renderer's format list is the kernel's, and the kernel's grew
 * over time with each addition taking the next free number. */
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
#ifndef VIRTIO_GPU_FORMAT_B10G10R10X2_UNORM
#define VIRTIO_GPU_FORMAT_B10G10R10X2_UNORM 233U
#endif
#ifndef VIRTIO_GPU_FORMAT_R10G10B10X2_UNORM
#define VIRTIO_GPU_FORMAT_R10G10B10X2_UNORM 308U
#endif
/* The formats narrower than a pixel of a screen's buffer, which are the ones
 * a renderer asks for and a screen does not. A window's depth buffer is two
 * bytes a pixel, a client's small textures are two, and the renderer names
 * each by its own number -- these are the renderer's list and not the device
 * protocol's, which stops at the pixel formats a framebuffer is made of. The
 * numbers travel to the device unchanged, because the device reads the
 * description and the renderer reads the number.
 *
 * They are named `VIRTIO_GPU_FORMAT_` with the rest because the two lists
 * share one numbering: the renderer's formats are the device's, extended. The
 * `Z` and `S` ones are the depth and stencil arrangements, and the `B5`/`B4`
 * ones are the sixteen-bit pictures. */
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
 * renderer's own numbers.
 *
 * These are the harder half of the same translation. A format is a byte order
 * and both vocabularies at least mean the same thing by it; a target and a
 * bind set are the renderer's internal enumeration of texture shapes and usage
 * flags, and the number a caller puts in the field is that enumeration's --
 * `2` is the two-dimensional texture, which is not the number any other
 * graphics API would give it.
 *
 * The names are the renderer's and not new ones, because there is nothing here
 * to rename: a caller of this library is a caller of the renderer's uapi, and
 * the value travels to the device unchanged. The guard is for the same reason
 * the formats' is -- the device side names these too. */
#ifndef VIRGL_TARGET_2D
#define VIRGL_TARGET_2D 2U
#endif
#ifndef VIRGL_BIND_RENDER_TARGET
#define VIRGL_BIND_RENDER_TARGET (1U << 1)
#endif
#ifndef VIRGL_BIND_SAMPLER_VIEW
#define VIRGL_BIND_SAMPLER_VIEW (1U << 3)
#endif
/* The bind a buffer used as data rather than as a picture carries. The command
 * buffer this library keeps for a stream that lives outside the device's own
 * buffers is one of these: the renderer never samples it, it only reads bytes
 * out of it, and a resource made with no bind at all is one the renderer would
 * have no reason to accept. */
#ifndef VIRGL_BIND_VERTEX_BUFFER
#define VIRGL_BIND_VERTEX_BUFFER (1U << 4)
#endif

/* The Direct Rendering Manager, in the shape the rest of the graphics world
 * asks for it.
 *
 * Nothing here is this system's invention. A compositor reaches the screen
 * through libdrm, libdrm speaks to the kernel through `ioctl` on a card node,
 * and the structures those ioctls carry are the uapi's. So this library is the
 * same kind of thing `libblockfs` is: what it holds is somebody else's
 * vocabulary -- a format on disk there, a set of numbers over a file
 * descriptor here -- and what it does with it is translate.
 *
 * What is translated *to* is the display protocol, which is this system's own
 * and which says the same things in fewer words: a framebuffer is a buffer the
 * display server made, setting a CRTC is pointing the scanout at one, and a
 * page flip is presenting one. The mapping is not invented either -- DRM's
 * model was made for a machine with one scanout, one connector and one CRTC,
 * which is what a virtio-gpu is -- so the translation is a renaming rather
 * than a decision.
 *
 * Nothing is where a Linux driver would keep it. There is no card node here
 * and no kernel driver behind one: what a caller holds is a connection to the
 * display server, and the mode objects are worked out from what that server
 * says about the machine. That is what makes it a library rather than a
 * driver -- the thing it is a front for is a service, and the service is
 * wherever it likes.
 *
 * The one place the model is thinner than Linux's: there is one of everything.
 * One CRTC, one connector, one encoder, one plane. A device with several
 * screens would need this library to grow, and it would grow in the same
 * direction -- the display protocol already reports how many scanouts there
 * are, and a connector per scanout is what DRM would call them. */

/* How many of each object a device may have. A virtio-gpu has one scanout in
 * the machines this runs on; the limits are here so that a device with more is
 * a device this library says it cannot describe rather than one it describes
 * wrongly. */
#define DRMDRV_CRTC_LIMIT 4U
#define DRMDRV_CONNECTOR_LIMIT 4U
#define DRMDRV_ENCODER_LIMIT 4U
/* Flips that have happened and not yet been read. A compositor reads them off
 * the card node; the queue is what stands between the device's answer and that
 * read, and a reader that stops reading is a reader whose queue fills and
 * whose later flips are dropped rather than waited for. */
#define DRMDRV_EVENT_LIMIT 32U

/* DRM mode object IDs share one namespace. OBJECT_ANY property queries must
 * resolve a plane without an accompanying type, as wlroots does. Reserve
 * distinct IDs for the fixed objects and properties before allocating FBs. */
#define DRMDRV_CRTC_ID 1U
#define DRMDRV_CONNECTOR_ID 2U
#define DRMDRV_ENCODER_ID 3U
#define DRMDRV_PLANE_ID 4U
#define DRMDRV_PROPERTY_TYPE_ID 5U
#define DRMDRV_PROPERTY_DPMS_ID 6U
#define DRMDRV_FIRST_FRAMEBUFFER_ID 7U

/* What kind of connector and encoder those two name, and whether anything is
 * plugged into one. The constants are in `drmioctl.h` with the rest of the
 * uapi's numbers, because they are the uapi's and belong next to the ioctls
 * that carry them rather than here where they would be a second copy to keep
 * in step. What was here was a wrong one: an encoder that says fifteen is
 * reporting itself as a virtual *connector*, and a compositor that trusted it
 * would go looking for a display path that is not there. */

/* A buffer the device can scan out, as the compositor names it.
 *
 * `handle` is the name a dumb buffer was given, `framebuffer` the name a
 * framebuffer was given, and they are separate numbers because DRM keeps them
 * separate: the buffer is memory and the framebuffer is the memory described
 * well enough for a device to read it -- its size, its stride and how many
 * bits a pixel is. One buffer can back more than one framebuffer, which is
 * what a compositor showing the same pixels at two depths would do.
 *
 * `memory` is the capability the display server handed over when the buffer
 * was made. It is kept because the caller has to be able to map the pixels,
 * and the map happens in this library's own address space -- the caller and
 * this library are one program. */
struct drmdrv_buffer {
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
    /* Where that memory is mapped in the program that called. It is this
     * process's address and means nothing to anyone else, which is why it is
     * here rather than being asked for again: it is the same mapping every
     * time it is wanted. */
    uintptr_t address;
    /* The display server's name for the same memory, which is what a present
     * is asked in terms of. */
    uint32_t identifier;
    /* The renderer's name for the same memory again, once a resource has been
     * made of it. Zero until then, and zero is not a name the renderer hands
     * out -- so it doubles as "this buffer has no resource", which is what a
     * caller asking about one needs to be told. */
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
     * shown and the time the compositor got round to asking. `tv_sec` and
     * `tv_usec` are what `struct drm_event_vblank` carries, and they are kept
     * in that shape here so that handing one over is a copy. */
    uint32_t tv_sec;
    uint32_t tv_usec;
};

/* What the machine's renderer is: the version of its description and how many
 * bytes that description is. A device that cannot render has no renderer at
 * all, and every request here fails on one -- there is no empty description,
 * because an empty one is a description a caller could build against.
 *
 * This is the machine rather than the screen. A screen is the same device
 * whether anything is behind it or not, and a program that means to draw
 * rather than to blit is the one that needs to know which it has. */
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
    /* The display server this device is reached through. */
    aether_handle_t session;
    aether_handle_t queue;
    uintptr_t mapping;
    aether_handle_t endpoint;
    /* What the server says the device is, fetched the first time a caller asks
     * a question only the device can answer -- and kept, because an identity is
     * the one thing about a device that cannot change while it is open. The
     * flag is what tells "not fetched yet" from "fetched and this is it",
     * which the zeroed structure alone cannot: a device that is not on a bus
     * has zeroes in its bus fields and is still an identity. */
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
     * in one of this device's buffers.
     *
     * A renderer builds its stream in memory of its own -- Mesa's command
     * buffer is ordinary heap -- and the display service can only read a stream
     * out of a buffer it made, because that is the memory it holds. So a stream
     * that is not inside a buffer is copied into this one, which is made the
     * first time it is needed and grown when a stream no longer fits. It is one
     * buffer per connection and not one per submission: a renderer reuses its
     * stream buffer, so the copy is into memory that is already the right
     * shape after the first frame.
     *
     * It is deliberately not in `buffers`: nothing a caller can name should
     * appear in a resources query, and
     * this is memory the library owns for itself. What it does share with the
     * table's entries is the display server's identifier, which is what a
     * submit request names. */
    struct drmdrv_buffer scratch;
    struct drmdrv_event events[DRMDRV_EVENT_LIMIT];
    unsigned int event_head;
    unsigned int event_count;
    /* The next identifier of each kind. They start at one and only go up:
     * a compositor that has given a framebuffer back and asks for another one
     * gets a name it has not seen before, which is what keeps a flip that has
     * been queued against the old one from being taken for the new one. */
    uint32_t next_handle;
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
 * has. This is the whole of what a card node's `open` does: after it, the
 * device's size and format are known and the mode objects can be described.
 *
 * The role is a compositor's, because that is what a caller of this is: a
 * device that hands out framebuffers and page flips is a device being driven,
 * and the fence the display server puts around the screen is what keeps a
 * console underneath from drawing over the top of it. */
int drmdrv_framebuffer_add(struct drmdrv *drm, uint32_t handle,
                           uint32_t *framebuffer);
int drmdrv_framebuffer_add_view(struct drmdrv *drm, uint32_t handle,
                                uint32_t width, uint32_t height,
                                uint32_t *framebuffer);
int drmdrv_framebuffer_remove(struct drmdrv *drm, uint32_t framebuffer);

int drmdrv_open(struct drmdrv *drm, aether_handle_t endpoint, uint64_t cookie);

/* Gives the connection back. Buffers are released with it, because they were
 * the display server's to begin with -- the memory a client maps is the
 * server's memory, and it goes when the connection does. */
void drmdrv_close(struct drmdrv *drm);

/* Answers a DRM ioctl, which is the whole of what a card node is for.
 *
 * `request` is the code and `argument` is the structure it names, in *this*
 * process's address space -- the one the caller allocated. That is the point
 * of answering it here rather than in a service: nine of these requests carry
 * pointers into the caller's own heap -- the arrays a resources query is
 * filled into, the mode list of a connector, the strings a version query wants
 * -- and an address means nothing in another address space. A request that
 * crossed a message queue would have to have those pointers rewritten into
 * offsets and copied, and the copying would be of exactly the memory a
 * compositor is trying to read; answering in place is both the simpler thing
 * and the faster one.
 *
 * Returns zero, or a negative `AETHER_*` code for a caller to turn into an
 * errno. A request this device does not answer returns `AETHER_NOT_SUPPORTED`
 * rather than zero, because a device that silently accepts what it does not do
 * is a compositor that believes it has set a mode.
 *
 * The card node's open and close are `drmdrv_open` and `drmdrv_close`: what a
 * file descriptor means here is a connection, and there is nothing left for an
 * ioctl to do about it. */
int drmdrv_ioctl(struct drmdrv *drm, unsigned long request, void *argument);

/* The card node, reached by the descriptor a program opened it as.
 *
 * A program does not call these; the `ioctl` its libc implements calls them,
 * from the one place a request on a card node is answered, and that is the
 * whole of the arrangement -- a compositor opens `/dev/dri/card0`, calls
 * `drmModeSetCrtc`, and the call arrives here without anything in between
 * having known it was not going to a card. So what these are is the seam, and
 * the descriptor is looked up in a table that this library keeps because a
 * descriptor is all the caller has.
 *
 * `number` is the card the descriptor names -- the minor of the node it was
 * opened as -- and it is what the display service is found by. It is passed
 * in rather than read here because it is a fact about the node, which the
 * caller learned when it opened it, and a descriptor is not a place to keep
 * facts about. A card node exists because the display server found a driver
 * registered as `display/<n>`; this is the other end of the same convention.
 *
 * The connection is made on the first ioctl and not on the open, so a card
 * that is opened and never asked anything costs nothing. See `card.c`.
 *
 * The answer is a negative `AETHER_*` code rather than a negative errno: an
 * errno number differs between the architectures this builds for, and the
 * translation belongs on the side that has an `<errno.h>`, which is the libc
 * or the port of libdrm rather than this library. */
int drmdrv_card_connect(int descriptor, uint32_t number);
int drmdrv_card_ioctl(int descriptor, uint32_t number, unsigned long request,
                      void *argument);
int drmdrv_card_close(int descriptor);
/* A descriptor the server has just copied, told to the table so that the copy
 * names the card the original names. A copy of something that is not a card is
 * the ordinary case and answers `AETHER_NOT_FOUND`, which the caller ignores --
 * see `card.c` for why a copy has to be recorded at all. */
int drmdrv_card_dup(int descriptor, int copy);

/* The same question asked of a card node rather than of a connection: see
 * `drmdrv_capset`. It is here for the same reason the other `card_` calls are
 * -- a program has a descriptor and not a connection, and a program that has
 * one should not have to know how the other is made. */
int drmdrv_card_capset(int descriptor, struct drmdrv_renderer *info, void *blob,
                       size_t length, size_t *written);

/* The same question asked of a card node rather than of a connection,
 * for the same reason as the call above. */
int drmdrv_card_parameter(int descriptor, uint32_t parameter, uint64_t *value);

/* `mmap` on a card node, which is the one request a card answers that is not a
 * DRM ioctl and is the reason these two are here rather than in `drmioctl.h`.
 *
 * On Linux the offset `MAP_DUMB` answers with names a range of the device's
 * own memory and the kernel makes the mapping when `mmap` is called with it.
 * There is no such range here: the pixels are memory the display server made
 * and this library mapped into the program when the buffer was created, so the
 * offset `MAP_DUMB` answers with *is* the address, and what `mmap` has to do
 * is recognise that and hand the same address back. Nothing is mapped, because
 * nothing needs to be -- a second window onto memory the program already has
 * would be a second thing to keep in step with the first.
 *
 * `drmdrv_card_map` is that recognition: it answers `AETHER_NOT_FOUND` when
 * the descriptor is not a card at all, which is what lets a caller try it
 * first and fall through to its own `mmap` for everything else, and
 * `AETHER_INVALID` when the offset is not where one of that card's buffers
 * lives -- an offset that names nothing is a request to map nothing, which is
 * not something to answer with a pointer.
 *
 * `drmdrv_card_mapped` is the other half, for `munmap`. A window this library
 * opened is not the program's to close: the memory behind it belongs to the
 * card, the buffer still names it, and it goes back when `DESTROY_DUMB` says
 * so. A caller that closed it early would leave a buffer whose pixels are no
 * longer reachable while the record still says they are, so the answer to
 * `munmap` of one of these is that there is nothing to do. */
/* The memory behind a buffer handle, for a caller that has a descriptor and
 * nothing else -- which is the C library, where the DRM requests arrive with
 * one. `drmdrv_buffer_memory` is the same question asked of a `struct drmdrv`
 * the caller already holds; this is the one a caller that has to find the card
 * first can ask.
 *
 * It is what an export is made of. The memory is the thing a file descriptor
 * can be made over, and the length is how much of it the file is to be, so a
 * caller handed both can hand the pixels to another program. */
int drmdrv_card_buffer_memory(int descriptor, uint32_t number, uint32_t handle,
                              aether_handle_t *memory, uint64_t *size);

/* The receiving end of the same pair, found by descriptor rather than by a
 * `struct drmdrv`: `drmdrv_buffer_import` over the card a descriptor names,
 * returning the handle the caller then uses everywhere a handle is used. It is
 * what `PRIME_FD_TO_HANDLE` is answered with -- the kernel's request that turns
 * a descriptor back into a buffer. */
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
 * `length` bytes and may be NULL to ask only for the two numbers. What the
 * description means is the renderer's business and not this library's: the
 * blob is handed on as the device gave it, because a driver is the only thing
 * that can read it and this is not one.
 *
 * The caller is told how long the description is whether or not there was room
 * for it, so a caller that asked with no room and found it wanted some can ask
 * again with it. */
int drmdrv_capset(struct drmdrv *drm, struct drmdrv_renderer *info, void *blob,
                  size_t length, size_t *written);

/* What the machine is, one question at a time: `parameter` is one of the
 * `AETHER_DISPLAY_PARAM_*` numbers and `value` is answered with what the
 * server says about it.
 *
 * The numbers are the uapi's -- `AETHER_DISPLAY_PARAM_3D_FEATURES` is the
 * uapi's `VIRTGPU_PARAM_3D_FEATURES` and so on down the list -- which is not a
 * coincidence but the point: the questions are the same questions, asked by
 * the same programs, and giving them a second set of numbers here would only
 * be a place for the two sets to disagree. So the ioctl that carries them
 * passes its number straight through.
 *
 * The one that matters most is the first. A renderer asks whether the machine
 * has one *before* it asks for the description it would compile against, and a
 * machine that is going to say no answers zero rather than refusing -- being
 * told there is no renderer is an answer, and a caller that could not tell it
 * from an unreachable server would have nothing to do with the difference.
 * A question the server has not been taught is refused, so that "not there"
 * and "not implemented" do not read the same. */
int drmdrv_parameter(struct drmdrv *drm, uint32_t parameter, uint64_t *value);

/* --- What the device is --------------------------------------------------- */

/* What the server says this device is: its name, and where it sits if it
 * arrived on a bus. The answer is cached, because it is the one thing about a
 * device that cannot change while the connection is open, and asking is a round
 * trip.
 *
 * This is asked by `DRM_IOCTL_VERSION` and by nothing else, which is what the
 * query is: a card node reporting what card it is. The library is not the one
 * that knows -- it holds a connection and nothing more -- so it asks the
 * service the connection reaches, and the service asks the driver. A name
 * written here would be a second program's belief about a device it has never
 * seen, and the name is not decoration: a userspace driver reads it to decide
 * which of its own drivers to load. */
int drmdrv_identity(struct drmdrv *drm, struct aether_display_identity *out);

/* Make a buffer's memory into a resource a renderer can draw into.
 *
 * `settings->buffer` is a handle from `drmdrv_buffer_create`, and what comes
 * back is the number every later request about it names it by -- a transfer or
 * a command stream. The memory is not copied and not reallocated: the resource
 * is a second thing the device knows the same bytes as, and both views of it
 * stay usable.
 *
 * A machine with no renderer refuses this, which is the same answer it gives
 * `drmdrv_capset`, and a caller that checks the renderer before it describes
 * one never reaches this. */
int drmdrv_resource(struct drmdrv *drm,
                    const struct aether_display_resource *settings,
                    uint32_t *resource);

/* Copy a box of a resource between the renderer and the memory the buffer is
 * made of, in the direction `settings->direction` names.
 *
 * This is the request that carries pixels across the line between what the
 * program can see and what the device can. Memory written by the client is
 * invisible to a draw until it has been sent up, and what a draw produced is
 * invisible to the client until it has been brought down -- so a renderer that
 * draws with a texture it filled itself makes this call, and one that wants to
 * look at what it drew makes it the other way.
 *
 * The stride and the layer stride are filled in by the display service, which
 * is the only party that knows how the memory was laid out. That is why this
 * is one call and not a structure the caller assembles: the two numbers a
 * client would have to guess are the two that make a wrong answer look like a
 * sheared picture rather than like a failure. */
int drmdrv_transfer(struct drmdrv *drm,
                    const struct aether_display_transfer *settings);

/* Run a stream of rendering commands in the renderer's context.
 *
 * `settings->buffer` is a handle from `drmdrv_buffer_create` that already has a
 * resource -- `drmdrv_resource` is what makes one -- and the stream is
 * `settings->length` bytes at `settings->offset` inside the memory that buffer
 * is made of. The bytes are read on the far side of the display service from
 * the server's own view of the memory, so the client's writes have to be in it,
 * which for a client that drew into the buffer they are.
 *
 * This is the call that makes the renderer do something rather than copy
 * something: a transfer moves pixels, and a stream is what draws with them. The
 * stream's own syntax is the renderer's and this library does not look inside
 * it.
 *
 * A machine with no renderer refuses this, and so does a buffer that has no
 * resource or a region that runs off the end of one. */
int drmdrv_submit(struct drmdrv *drm,
                  const struct aether_display_submit *settings);

/* The address `mmap` should be called with to reach a buffer's memory.
 *
 * There is nothing to map: the buffer's pixels are already mapped into this
 * program, and what a caller needs is the number `mmap` will recognise -- see
 * `drmdrv_card_map`. A handle that names no buffer is a not-found rather than a
 * zero, because zero is a real offset and mapping at it would be mapping
 * something else entirely. */
int drmdrv_map(struct drmdrv *drm, uint32_t handle, uint64_t *offset);

/* Run a command stream that lives at an address of the caller's, wherever that
 * is.
 *
 * This is what `DRM_IOCTL_VIRTGPU_EXECBUFFER` is a translation of, and it is
 * the call that knows both places a stream can live. A stream inside one of
 * this device's buffers is submitted in place: the display service holds that
 * memory and can read it, so nothing is copied. A stream anywhere else -- which
 * is where a renderer's own command buffer lives, since it is ordinary heap --
 * is copied into a buffer this library keeps for the purpose and submitted from
 * there, because a service on the far side of a message cannot be handed an
 * address of this process's.
 *
 * The copy is per submission and the buffer is reused, so a renderer that comes
 * back with a stream of the same size pays one memcpy and no round trips beyond
 * the submit itself. */
int drmdrv_execbuffer(struct drmdrv *drm, const void *command, size_t length);

/* --- Buffers -------------------------------------------------------------- */

/* Makes a buffer the device can scan out and a framebuffer naming it, which is
 * what DRM does in two steps and what a compositor always does in that order.
 * The pixels are mapped into this program's address space and the address is
 * returned: there is no separate `map` step here because there is nothing to
 * defer -- the memory is a capability that arrived with the answer, and the
 * only thing a second call could add is a chance to forget.
 *
 * `out` is filled in with the names and the address, and the memory is the
 * caller's to draw into until `drmdrv_buffer_destroy`. */
int drmdrv_buffer_create(struct drmdrv *drm, uint32_t width, uint32_t height,
                         uint32_t format, struct drmdrv_buffer *out,
                         void **pixels);

/* Renderer resources can have mip levels, layers or padded rows beyond the
 * base image. Allocate at least minimum_size bytes of shared backing. */
int drmdrv_buffer_create_sized(struct drmdrv *drm, uint32_t width,
                               uint32_t height, uint32_t format,
                               uint64_t minimum_size, struct drmdrv_buffer *out,
                               void **pixels);

/* Takes up a buffer another program made, from the memory it is made of.
 *
 * This is the receiving half of the pair whose sending half is
 * `drmdrv_buffer_memory` followed by the import described in
 * `aether/display.h`: a program that has been given a descriptor for another
 * program's buffer has, in the end, a handle to the memory, and this is what
 * turns that into a record it can hand to its own renderer.
 *
 * The memory is the caller's when this fails and this library's when it
 * succeeds -- the same arrangement `drmdrv_buffer_create` has with the
 * capability it is handed, and for the same reason: a record that exists is a
 * record that will be freed, and the memory goes with it.
 *
 * `length` is how much of the memory to hand over, and it is the caller's
 * because only the caller knows whether it holds the whole object or a part of
 * one -- what comes back from the descriptor is both the file's length and the
 * room it has, and which of the two to send is a decision about the transfer
 * rather than about the buffer. */
int drmdrv_buffer_import(struct drmdrv *drm, aether_handle_t memory,
                         uint64_t length, struct drmdrv_buffer *out);

/* The address a buffer's pixels are at, for a caller that has the name and
 * not the record. */
void *drmdrv_buffer_pixels(struct drmdrv *drm, uint32_t handle);

/* The memory a buffer is made of. A caller that has to hand the pixels to
 * something else -- a `mmap` that happens outside this library, say -- needs
 * the capability rather than the address, because a mapping is made from the
 * first and only ends up at the second. */
int drmdrv_buffer_memory(struct drmdrv *drm, uint32_t handle,
                         aether_handle_t *memory, uint64_t *size);

/* Whether `address` is where this device has a buffer mapped, with at least
 * `size` bytes there. It is a question and not a lookup: the caller is asking
 * whether an address is one of ours, which is what both halves of `mmap`
 * handling need and neither of them wants the record for. */
bool drmdrv_buffer_mapped(struct drmdrv *drm, uintptr_t address, size_t size);

/* Whether a range of addresses lies inside one of this device's buffers, and
 * where inside it.
 *
 * This is `drmdrv_buffer_mapped`'s sibling for the case the address is not the
 * start of a buffer but somewhere within one: a command stream is
 * `length` bytes starting at an address the caller chose, and the request that
 * carries it names the buffer and an offset into it rather than an address. The
 * answer is the buffer and the byte offset, which together name the region the
 * same way the display protocol does.
 *
 * A range that starts inside a buffer and runs off its end is not contained and
 * is answered false, so a caller never gets a buffer whose bytes are not all
 * there -- the arithmetic is checked rather than wrapped. */
bool drmdrv_buffer_containing(struct drmdrv *drm, uintptr_t address,
                              size_t length, struct drmdrv_buffer **buffer,
                              size_t *offset);

int drmdrv_buffer_destroy(struct drmdrv *drm, uint32_t handle);

/* --- Modesetting ---------------------------------------------------------- */

/* Points the screen at a framebuffer, which is a full modeset: DRM would take
 * a connector, a CRTC and a mode here, and this device has exactly one of
 * each, so what is left to say is which buffer. */
int drmdrv_set_crtc(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer);
int drmdrv_set_dpms(struct drmdrv *drm, uint32_t value);

/* Hands a framebuffer to the device and asks to be told when it is being
 * shown. The call returns as soon as the device has taken it; the answer is an
 * event, and it arrives on the queue `drmdrv_event_read` drains.
 *
 * `user_data` is the caller's and comes back in the event untouched, which is
 * how a compositor tells which of its own flips this one was -- DRM's own
 * arrangement, kept because the numbers a compositor keeps are the only ones
 * that mean anything to it. */
int drmdrv_page_flip(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer,
                     uint64_t user_data);

/* Collects the flips the device has finished. The work of noticing happens
 * here rather than in the read because there is nothing to wait on: the answer
 * to a present arrives on the connection's queue and is turned into an event
 * as soon as it does, so a caller that never reads is a caller whose queue
 * fills and who then learns nothing.
 *
 * Returns the number of events written, which is zero when nothing has
 * finished since the last call. */
unsigned int drmdrv_poll(struct drmdrv *drm);

/* Takes one event off the queue. Returns false when there is none. */
bool drmdrv_event_read(struct drmdrv *drm, struct drmdrv_event *out);

/* How many events are waiting. The queue outlives the call that filled it --
 * a flip finished while the program was doing something else is still a flip
 * it has not been told about -- so a caller asking whether there is anything
 * to hand over asks this rather than counting what the last poll returned. */
unsigned int drmdrv_event_count(struct drmdrv *drm);

/* Waits for the device to say something, without taking it. The answer to a
 * present is the one thing this library asks for and does not wait on, so this
 * is where a program waiting to be told a frame is on the screen is waiting.
 *
 * What it waits for is left for `drmdrv_poll` to take, which is the point:
 * there is one place that reads the queue and folds what it finds, and a
 * second reader would be a second place for an answer to be lost between. */
int drmdrv_wait(struct drmdrv *drm);

/* --- The card as a descriptor the library answers for --------------------- */

/* The two calls below are what a descriptor opened from a card node answers
 * `read` and `poll` with, and they are here rather than in the port of libdrm
 * because the descriptor's meaning is this library's: it is the number a
 * program got from libseat, and what makes it a card is the connection this
 * library made when the program first asked the card something.
 *
 * They answer AETHER_NOT_FOUND for a descriptor that is not a card, which is
 * what lets their caller go on and put the number to the server. A card the
 * program has opened and not yet asked anything about is one of those: the
 * connection is made on the first request, so until then there is nothing here
 * that knows the number -- see `card.c`. A program that reads its card before
 * making a request is a program that has nothing to be told yet. */
int drmdrv_card_pending(int descriptor, bool *pending);
int drmdrv_card_read(int descriptor, void *buffer, size_t size, bool wait,
                     size_t *actual);

#endif
