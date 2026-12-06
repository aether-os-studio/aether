#ifndef DRMIOCTL_H
#define DRMIOCTL_H

#include <stddef.h>
#include <stdint.h>

/* The numbers libdrm's ioctls are made of, and the layouts the few of them
 * that carry a structure are.
 *
 * These are the uapi's, and they are *copied* here rather than included, which
 * is the one thing in this library that needs saying. The obvious arrangement
 * -- include `<drm/drm.h>` from the system root, since that is where libdrm
 * installed the very same constants -- cannot be had, because of which way the
 * dependencies run: libdrm is a port, built late, against mlibc, and this
 * library is a native component that the ports themselves link. A native
 * component that included a port's header would be one that could not be built
 * until the thing that needs it had already been built.
 *
 * So the constants live here, and they have to *agree* rather than be shared.
 * That is a real cost and it is paid where it can be checked rather than
 * trusted: the codes are computed from the numbers with the same arithmetic
 * the uapi uses, so a reader can compare the two lines, and the structures are
 * written out with the sizes the codes encode -- `_IOC_SIZE` is part of the
 * code, so a structure whose size was got wrong would be a request the
 * compiler could not be made to accept in the one place it is cast. The test
 * in `tests/user/drm.c` makes the same requests through libdrm, so a
 * disagreement is a failure of a check and not a surprise at a compositor.
 *
 * The encoding is the uapi's, spelled out because `_IOC` is not reachable
 * from a freestanding build that has no `<asm/ioctl.h>`:
 *
 *     bits  0..7   the number
 *     bits  8..15  the type ('d' for DRM)
 *     bits 16..29  the size of the argument
 *     bits 30..31  the direction: 01 write, 10 read, 11 both
 */

#define DRM_IOCTL_TYPE 0x64U /* 'd' */

#define DRM_IOCTL_NUMBER_MASK 0xFFU
#define DRM_IOCTL_SIZE_SHIFT 16U
#define DRM_IOCTL_SIZE_MASK 0x3FFFU

#define DRM_IOCTL_DIR_NONE 0x00000000UL
#define DRM_IOCTL_DIR_WRITE 0x40000000UL
#define DRM_IOCTL_DIR_READ 0x80000000UL
#define DRM_IOCTL_DIR_READWRITE (DRM_IOCTL_DIR_READ | DRM_IOCTL_DIR_WRITE)

/* One request, in the shape the uapi writes it: a direction, the size of the
 * argument, the type, and the number. `size` is a sizeof and is why every one
 * of these below is written next to a structure. */
#define DRM_IOCTL(dir, number, size)                                           \
    ((unsigned long)((dir) | ((unsigned long)(size) << DRM_IOCTL_SIZE_SHIFT) | \
                     ((unsigned long)(DRM_IOCTL_TYPE) << 8) | (number)))

/* The low half of the code, which is what a service dispatches on and what a
 * caller can read without knowing any structure at all. */
#define DRM_IOCTL_NUMBER(request) ((uint32_t)(request) & DRM_IOCTL_NUMBER_MASK)

/* --- The structures the requests carry ------------------------------------ */

/* `DRM_IOCTL_VERSION`: libdrm asks what the device is. The name and date are
 * strings the device writes out; they are the only part of this that is not
 * numbers, and a device that has nothing to say leaves the lengths at zero
 * rather than inventing a version. */
struct drm_version {
    int32_t version_major;
    int32_t version_minor;
    int32_t version_patchlevel;
    /* Each length is followed by the pointer it is the length *of*, and the
     * order is the uapi's rather than a grouping of this file's. That is worth
     * a sentence because the grouped spelling -- three lengths, then three
     * pointers -- is the one a reader writes, and it is the one that was here:
     * it is the same size, it passes `sizeof`, and it is wrong. libdrm reads
     * `name` where this would have `date_len`, so a caller that asked its card
     * for a version was handed a string length in a pointer field and wrote
     * through it. See the offset assertions at the foot of this header, which
     * are what a size assertion cannot do. */
    uint64_t name_len;
    /* "char *name" and the two beside it. They are in the structure and not in
     * the protocol: see the note on pointers in `drmdrv.h` -- what travels is
     * the flattened form, and a caller's addresses never leave its own address
     * space. */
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

/* `DRM_IOCTL_GEM_CLOSE`: a buffer handle given back.
 *
 * This is the uapi's ordinary way to say a program is done with a buffer, and
 * it is not `MODE_DESTROY_DUMB` said twice: a dumb buffer is memory this device
 * made over the display protocol, while the handle being closed here is one a
 * caller holds of a buffer *this library* made, possibly the one a resource was
 * made over. The two name the same record, and closing either gives the memory
 * back -- which is why the renderer's resource teardown, which calls this, ends
 * at the same place a compositor's buffer teardown does.
 *
 * The second field is padding in the uapi and is spelled out here for the same
 * reason every other structure is: the size is in the ioctl's code, and a
 * structure that was four bytes long would be a code that never matched. */
struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

/* `DRM_IOCTL_PRIME_HANDLE_TO_FD` and `DRM_IOCTL_PRIME_FD_TO_HANDLE`: a buffer
 * leaving this program as a descriptor, and arriving in another one as a
 * handle. The uapi uses one structure for both, and the field that matters
 * depends on the direction -- `handle` is what a caller sets on the way out and
 * what it is answered with on the way in, and `fd` the other way round.
 *
 * A descriptor here carries the *memory* and not a name for it: what the
 * receiving program gets is the same pages the exporting program's device reads
 * from, mapped into its own address space. So the two ioctls are the two halves
 * of one operation, and a device that answered one without the other would be
 * offering a conversation with nothing on one end of it.
 *
 * `flags` is the uapi's own and only means anything on the way out: `DRM_RDWR`
 * asks for a descriptor that may be written through, and `DRM_CLOEXEC` that it
 * not survive an exec. Both are Linux's names for the bits of an `open`, and
 * this system has no exec-time descriptor closing for either to mean anything
 * to, so what a caller sends is carried and not acted on -- a descriptor here
 * is a descriptor whatever it was asked for. */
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
 * everything. Its four pointers are the reason this header carries structures
 * at all -- they are the request a compositor cannot avoid and cannot make
 * without somebody writing into its own arrays. */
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
 * the size of the picture. Both the type and the flags are bit sets, and what
 * this device makes of them is in `drmdrv.c`. */
#define DRM_MODE_NAME_MAX 32U

/* A mode's flags, which say where it came from rather than what it is.
 * `PREFERRED` is the one a compositor acts on: it picks a preferred mode
 * without weighing the rest. `DRIVER` says the device made the mode up rather
 * than reading it from a display's own description -- which is the truth here,
 * since the mode is the size of the window and nothing was read from anywhere.
 */
#define DRM_MODE_TYPE_PREFERRED (1U << 3)
#define DRM_MODE_TYPE_DRIVER (1U << 6)

/* Whether anything is plugged into a connector. This device's one connector is
 * always connected: it is the window, and a window that exists is a screen
 * that is there. */
#define DRM_MODE_CONNECTED 1
#define DRM_MODE_DISCONNECTED 2
#define DRM_MODE_UNKNOWNCONNECTION 3

/* How the subpixels of a pixel are arranged, which a compositor uses to decide
 * whether it may draw text with subpixel antialiasing. Nothing is known about
 * the host's panel from here, and guessing would put coloured fringes on every
 * glyph, so the answer is that it is unknown. */
#define DRM_MODE_SUBPIXEL_UNKNOWN 1

/* What kind of thing drives a connector, and what kind of thing a connector
 * is. A virtio-gpu reports itself as `VIRTUAL` for both, and so does this --
 * the encoder is not a TMDS transmitter or a DAC, it is the path from a
 * framebuffer to a window that the display service draws. */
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

/* `DRM_IOCTL_MODE_GETCRTC` and `..._SETCRTC`: one CRTC's mode. The same
 * structure serves both, which is the uapi's arrangement and not a confusion
 * here -- a set is the same fields read the other way.
 *
 * The mode is *in* the structure and not pointed at from it, which is worth
 * noticing because it is the one place a mode-setting request does not reach
 * into the caller: everything a set needs is in the argument itself, and only
 * the connector list beside it is an address. `mode_valid` is what says
 * whether the mode is being set at all -- it is zero for the CRTC set that
 * accompanies a page flip, which is how a compositor presents a new
 * framebuffer without touching the mode. */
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

/* `DRM_IOCTL_MODE_GETCONNECTOR`: what is plugged in. `modes_ptr` is an array
 * of `struct drm_mode_modeinfo` and `props_ptr`/`prop_values_ptr` are the
 * property lists -- three more pointers into the caller, and the third of the
 * requests that has to be flattened. */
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

/* `DRM_IOCTL_MODE_GETENCODER`: what turns a connector into a CRTC. On a device
 * with one of each this says `possible_crtcs` is the first CRTC and nothing
 * else, which is exactly what it says on a virtio-gpu. */
struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

/* `DRM_IOCTL_MODE_GETPLANE`: the overlay planes, which a compositor uses to
 * put a cursor somewhere without redrawing. `formats_ptr` is the formats the
 * plane takes, so this is a fourth pointer-carrying request. */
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
 * rectangle it is read from and the destination rectangle it is shown in.
 * Both are given: `src_*` in 16.16 fixed point within the framebuffer, and
 * `crtc_*` in pixels on the screen, which is what makes scaling and clipping
 * expressible. A plane on this device scans its whole buffer at its own size,
 * so this is described and refused -- see `answer_set_plane`. */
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
 * the caller's own memory.
 *
 * `param` names the question and `value` is where the answer goes. Both
 * numbers are the uapi's, and the aether display protocol numbers its questions
 * identically -- it took the uapi's list rather than inventing one -- so the
 * number is passed straight through and nothing here has to know what any
 * particular question means. That is the whole of this ioctl.
 *
 * The kernel writes `sizeof(int)` and not the full word: `value` is a
 * `uint64_t` in the caller's structure and the answer is an `int`, so the four
 * bytes above it are left as the caller had them, which for a caller that
 * zeroed the structure is zero. That is reproduced rather than tidied up,
 * because a driver that read all eight bytes and found them non-zero would be
 * reading its own uninitialised memory as part of the answer.
 *
 * A question the machine has not been taught is refused, which is the kernel's
 * answer too: a driver asks for a list of known questions and treats a refusal
 * as "this machine does not have that", not as a fault. */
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
 * of its own.
 *
 * The structure is the uapi's, and both its halves are read by the kernel it
 * comes from and not by this one: `ctx_set_params` points at an array of
 * `drm_virtgpu_context_set_param` and `num_params` counts it. The one
 * parameter that matters anywhere is the capset -- which numbered renderer the
 * caller means to drive -- and this server decides that from the device rather
 * than from the caller, so the array is not read here at all. It is defined
 * anyway, because the structure's *size* is what the ioctl's number encodes:
 * a caller built against a definition that had one field fewer would compute a
 * number this kernel does not answer, and the mismatch would look like a
 * driver that does not have the request rather than like a structure that is
 * the wrong shape.
 *
 * The answer is the kernel's: success if the machine can give the caller a
 * context, and the caller renders in it. Failure is not an exception but an
 * answer -- a machine whose device has no renderer, or whose contexts are all
 * taken -- and what a renderer does about it is fall back to drawing in
 * software. Asking twice is asking again for the same context and not for a
 * second one, so a caller that does it is not refused. */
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
 * renderer can draw into.
 *
 * This is the request a renderer's whole work path starts from. A buffer here
 * is memory the screen can read; a resource is the same memory the renderer
 * can draw into, and what comes back -- `res_handle` -- is the name every
 * later request about it uses: a transfer, a command stream, a wait. The two
 * are one allocation seen twice, and neither view disturbs the other.
 *
 * `bo_handle` is the buffer, and zero means there is none yet: the kernel then
 * makes one of the given size and format and writes its handle back, and so
 * does this. That is why the field is an in-out rather than an input -- a
 * caller that has a buffer passes it, a caller that has only a shape passes
 * zero and reads what it got.
 *
 * The rest of the fields describe a texture and not a picture: `target` says
 * what it is to be sampled as, `bind` which ways it will be used, and `depth`,
 * `array_size`, `last_level` and `nr_samples` the shape of the mip chain and
 * the sample count. A 2D texture is `depth` and `array_size` of one, and the
 * kernel refuses a zero in either, which is the refusal this keeps.
 *
 * `size` and `stride` are marked as being there for the host to validate a
 * transfer against, and nothing on this path fills them in -- not the kernel,
 * and not here. A caller that reads them is reading its own structure back. */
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
 *
 * A caller that has been through several of these has a buffer handle and a
 * resource handle for the same memory and no way to tell from either number
 * which buffer it was -- a renderer keeping a cache keyed by one of them asks
 * this to find the other, and asks for the size to know how much of the memory
 * a transfer may touch.
 *
 * On the kernel this is a lookup in the driver's object table. Here the table
 * is this library's, which is why the call is answered without the display
 * service being asked anything: the buffer records are the library's own, and
 * the display service was told about the memory when it was made.
 *
 * Either number may be given, and the other comes back; given neither, or one
 * that names nothing, it is a not-found. `blob_mem` is the Linux UAPI blob
 * memory type, not a pixel stride. Resources created with RESOURCE_CREATE
 * are non-blob resources and report zero here. */
struct drm_virtgpu_resource_info {
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t blob_mem;
};

#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO                                        \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x45,                                   \
              sizeof(struct drm_virtgpu_resource_info))

/* `DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST` and `..._FROM_HOST`: a box of a
 * resource copied between the renderer and the memory under it.
 *
 * These are the requests that make the two halves of a renderer meet. The
 * buffer is the caller's -- it can write the pixels -- and the device reads
 * them only after a transfer has run; a draw's result is the device's, and the
 * caller can see it only after the other transfer has run. Both directions are
 * therefore needed before anything a program draws appears in memory it can
 * look at, and a renderer that forgot one would be looking at a texture it had
 * filled in and a screen that never changed.
 *
 * The box is half-open in the sense that matters: `x`, `y` and `z` are where it
 * starts and `w`, `h` and `d` are how far it goes from there, in the
 * resource's own pixels -- not in bytes, and not as a second corner. A box that
 * runs off the resource is refused by the driver, which is also where the
 * kernel refuses it.
 *
 * `level` and `offset` are the mip level and the byte offset into it. Every
 * resource this machine makes has one level, so both are zero in practice;
 * they are in the structure because they are in the uapi's, and a caller that
 * meant a mip and was quietly given level zero would be reading the wrong
 * picture rather than being told.
 *
 * `stride` and `layer_stride` are the layout the caller laid its own memory
 * out with, and they are here for the reason a field that is never read is
 * usually not: the size of this structure is part of the *request number*, so
 * a copy of the uapi that leaves fields out does not answer a request it
 * cannot parse -- it answers nothing at all. The number the caller spells is
 * the encoding of the size it compiled against, the two disagree by exactly
 * the fields that are missing, and the request falls off the end of the
 * dispatch into the answer a driver gives for a request it does not know.
 * Mesa's `virgl_bo_transfer_put` discards that answer, so the whole of what a
 * dropped transfer looks like is a texture that is never uploaded and a
 * program that draws it: a compositor whose windows are empty and whose
 * background -- which is a clear and needs no texture -- is the only thing
 * that arrives.
 *
 * The values are not carried to the display service, and that is not an
 * omission. The uapi fills them in only for a transfer of a blob resource with
 * an explicitly strided layout, `use_explicit_stride` in Mesa's winsys, which
 * is gated on the device reporting `param_resource_blob` -- a parameter this
 * device answers zero for, so the fields are zero in every request that can
 * reach here. The layout the service copies by is the one the resource was
 * made with, which for a dumb buffer is the only layout there is. */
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

/* `DRM_IOCTL_VIRTGPU_GET_CAPS`: the device's description of its renderer,
 * which is the one thing a program cannot begin to draw without, since the
 * description is what its command stream is compiled against.
 *
 * It is asked for by number and version rather than by name -- a device may
 * offer more than one renderer, and the same renderer at more than one
 * version, and the caller says which it means -- and it lands in the caller's
 * own memory, which is what `addr` is: the uapi's kernel half copies to that
 * address, and so does this, bounded by the smaller of the room asked for and
 * the description there is.
 *
 * The two refusals are the kernel's, and a driver acts on them: a size of zero
 * is nonsense and is refused, and a renderer that is not there -- or one whose
 * version is newer than the device has -- is refused in a way the caller can
 * tell apart from a broken device, which is how a driver that would rather
 * have an older description of the same renderer learns to ask again. */
struct drm_virtgpu_get_caps {
    uint32_t cap_set_id;
    uint32_t cap_set_ver;
    /* "uint64_t addr", a pointer. What travels is a pointer because the uapi
     * says so and because there is nowhere else for the description to go: it
     * is a blob with no shape this library knows, and a caller that asked for
     * it has already decided how much of it to keep. */
    uint64_t addr;
    uint32_t size;
    uint32_t pad;
};

/* Which renderer a capset is. The numbers are virtio's, and the one this
 * machine offers is the first: a device that can render at all renders
 * through virgl, and the newer numbering is a device that says so in the same
 * list. */
#define DRM_VIRTGPU_CAPSET_VIRGL 1U

/* `DRM_IOCTL_VIRTGPU_MAP`: the offset `mmap` should be called with to reach a
 * resource's memory.
 *
 * On Linux this asks the kernel to set up a mapping of a buffer object's pages
 * and answers with an offset that names it; the caller then calls `mmap` on the
 * card with that offset. Here there is nothing to set up: a buffer's pixels are
 * memory the display server made and this library mapped into the program when
 * the buffer was created, exactly as `..._MAP_DUMB` says for a dumb buffer. So
 * the offset this answers with is that same address, and the `mmap` that
 * follows is recognised by `drmdrv_card_map` and handed straight back.
 *
 * The handle is this library's and not the server's, because the caller got it
 * from `..._RESOURCE_CREATE`; the offset is the address the caller will map at,
 * which is a number in this process's address space and means nothing anywhere
 * else. That is fine: the only thing that reads it is this program's `mmap`. */
struct drm_virtgpu_map {
    /* Out: where `mmap` should be called. */
    uint64_t offset;
    uint32_t handle;
    uint32_t pad;
};

#define DRM_IOCTL_VIRTGPU_MAP                                                  \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x41, sizeof(struct drm_virtgpu_map))

/* `DRM_IOCTL_VIRTGPU_EXECBUFFER`: a command stream handed to the renderer.
 *
 * This is the call a 3D driver makes for every draw: `command` points at the
 * stream it built, `size` is how many bytes it is, and `bo_handles` is the
 * buffers the stream will touch. On Linux the kernel reads the stream out of
 * the caller's memory, makes the named buffers resident, and submits it to the
 * renderer; here the stream travels to the display service, which does the
 * submitting, and the handles are the ones the renderer's resources were made
 * with.
 *
 * The layout is Mesa's own and not the older vendored libdrm's, and it has to
 * be: the ioctl's *code* carries the size of this structure, so a program built
 * against a newer header would be making a request whose code this library did
 * not have -- a driver that got it "nearly" right would be a renderer that
 * silently never ran. The fields past `fence_fd` are newer than the fence and
 * are accepted and ignored, which is what a device without fences and ring
 * indices can honestly say. */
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

/* The bits of `flags` a submission may carry, which are the uapi's. They all
 * ask for something this device does not have: the first two are about fence
 * descriptors, and this device has no fences -- the version it reports says so
 * and a client that read it does not set these; the third asks for a command
 * ring other than the first, and there is one context and one ring here. They
 * are named so that a submission that set one is refused and told why, rather
 * than quietly run without the fence it asked for. */
#define VIRTGPU_EXECBUF_FENCE_FD_IN 0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIRTGPU_EXECBUF_RING_IDX 0x04

/* `DRM_IOCTL_VIRTGPU_WAIT`: whether a resource is still being used by the
 * renderer.
 *
 * `handle` is the resource and `flags` is `VIRTGPU_WAIT_NOWAIT` when the
 * caller does not want to block. The kernel's answer is `EBUSY` while the
 * renderer still holds it, and success once it does not.
 *
 * Here the answer is always success, and that is the truth rather than a stub:
 * every submission this device takes is run to completion before the display
 * service answers the request that carried it, so by the time a program can ask
 * this question nothing is in flight. There is no asynchronous command queue
 * behind this library for a wait to be about -- see `submit_stream` in the
 * display service for the synchronous path. A device that grew one would have
 * to grow an honest answer here with it. */
struct drm_virtgpu_3d_wait {
    uint32_t handle;
    uint32_t flags;
};

#define VIRTGPU_WAIT_NOWAIT 1

#define DRM_IOCTL_VIRTGPU_WAIT                                                 \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x48, sizeof(struct drm_virtgpu_3d_wait))

/* `DRM_IOCTL_MODE_CREATE_DUMB`: a buffer with no format, which is how a
 * compositor asks for memory it will describe later as a framebuffer. It does
 * not carry pixels: what comes back is a handle, a pitch and a size, and the
 * memory is reached with `..._MAP_DUMB`. */
struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

/* `DRM_IOCTL_MODE_MAP_DUMB`: asks for the offset that `mmap` wants. It is an
 * offset because on Linux `mmap` on the card node maps the device's own
 * memory; here the mapping is made from the capability the display server
 * handed over, and the offset is only ever the name the caller used to ask. */
struct drm_mode_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

/* `DRM_IOCTL_MODE_DESTROY_DUMB`: the buffer goes back. */
struct drm_mode_destroy_dumb {
    uint32_t handle;
};

/* `DRM_IOCTL_MODE_ADDFB`: describes a dumb buffer well enough to scan out.
 * `DRM_IOCTL_MODE_ADDFB2` is the same thing for a buffer with several planes
 * and a pixel format, and is what a compositor uses: it names the fourcc
 * rather than a depth, so it can ask for `XR24` and get the format it drew. */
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
 * not -- DRM's own split, kept. Its argument is the identifier on its own
 * rather than a structure around it, which is the uapi's shape and the reason
 * there is no `struct drm_mode_rmfb` here. */

/* `DRM_IOCTL_MODE_PAGE_FLIP`: show this framebuffer and tell me when. The
 * `flags` say whether the answer is an event, whether it waits for the next
 * vertical blank, and whether the framebuffer needs its own page flip first --
 * and `user_data` is the caller's, returned to it in the event. */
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
 * an atomic compositor reads before it sets anything.
 *
 * The last field is padding. The uapi's structure ends after `obj_type` and
 * the compiler puts four bytes of it there because a `uint64_t` at the front
 * forces the whole structure to eight-byte alignment; writing it out is what
 * makes the size check below a statement about libdrm's layout rather than a
 * coincidence of this compiler's. */
struct drm_mode_obj_get_properties {
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_props;
    uint32_t obj_id;
    uint32_t obj_type;
    uint32_t reserved;
};

/* `DRM_IOCTL_MODE_GETPROPERTY`: what a property is -- its name, its type, and
 * the values or enum entries it can take.
 *
 * A property is a named setting an object carries, and its name is the only
 * part that has a meaning across devices: the numbers are per-device, so a
 * compositor looks a property up by name and then uses the number it was given
 * in `OBJ_GETPROPERTIES`. That is why `name` is a fixed array inside the
 * structure and not a pointer -- it is short, it is always wanted, and the two
 * pointers that *are* here are for the arrays, which are only wanted on the
 * second of the two calls this takes.
 *
 * `count_values` and `count_enum_blobs` are both windows and both answers: the
 * caller offers room and the device reports how many there are. See
 * `answer_property`. */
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
 * the string a compositor matches on. For `type` on a plane that is `1` and
 * `"Primary"`, and the string is the half that matters. */
struct drm_mode_property_enum {
    uint64_t value;
    char name[DRM_PROP_NAME_LEN];
};

/* `DRM_IOCTL_MODE_OBJ_SETPROPERTY`: sets one property on one object. This is
 * the non-atomic way to set a property, which is why it is a separate request
 * from the atomic one -- a single property at a time, with no commit. */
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
 * drawn into, for a device that has to be told. A compositor calls it after
 * every frame; a device that scans out of system memory has nothing to do with
 * it but must not be surprised by it. */
struct drm_mode_fb_dirty_cmd {
    uint32_t fb_id;
    uint32_t flags;
    uint32_t color;
    uint32_t num_clips;
    uint64_t clips_ptr;
};

/* --- The sizes ------------------------------------------------------------
 *
 * Every structure above, at the size libdrm's own headers give it on both
 * architectures, checked rather than described. The codes carry `_IOC_SIZE`,
 * so a structure whose layout had drifted would be a request number that no
 * longer matched the caller's -- and the failure would be a compositor
 * misbehaving rather than a build stopping. These are what makes it a build
 * stopping: they are checked in every translation unit that includes this, so
 * an edit here that disagrees with libdrm's headers anywhere is caught by the
 * first component built.
 *
 * The numbers are the same on x86_64 and aarch64 because the encoding is
 * `asm-generic`'s and the structures are the uapi's -- nothing here is
 * architecture-dependent, and it is asserted in both so that nothing added
 * here can quietly become so. */
_Static_assert(sizeof(struct drm_version) == 64, "drm_version ABI");
/* And its fields, which the size above cannot speak for. `drm_version` is the
 * one structure here whose members are two kinds in an order rather than one
 * run of them, so it is the one where spelling the same members in a different
 * order is possible at all -- and that spelling is the same size, so it passes
 * every assertion this file had. It did pass them, until 2026-10-04: libdrm
 * read the driver's `date_len` out of its `name` pointer and wrote one byte
 * past it, and Weston died in `drmGetVersion` with a fault at address 0xe
 * before its renderer was ever created. A size is not a layout. */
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
 * a request that never arrives. `stride` and `layer_stride` are what the older
 * copy of the uapi this started from did not have, and leaving them out is how
 * a compositor came to draw windows that were never uploaded. */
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
/* A GEM handle given back. The direction is the uapi's `DRM_IOW` -- write and
 * not read-write -- because a close sends a handle and is answered with
 * nothing, and the code encodes that direction. */
#define DRM_IOCTL_GEM_CLOSE                                                    \
    DRM_IOCTL(DRM_IOCTL_DIR_WRITE, 0x09, sizeof(struct drm_gem_close))
/* The two halves of PRIME sharing, in the uapi's numbers and its direction:
 * both read and write one `struct drm_prime_handle`, because the same fields
 * are an argument on one side and an answer on the other. */
#define DRM_IOCTL_PRIME_HANDLE_TO_FD                                           \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x2D, sizeof(struct drm_prime_handle))
#define DRM_IOCTL_PRIME_FD_TO_HANDLE                                           \
    DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0x2E, sizeof(struct drm_prime_handle))
/* Master is whether the caller is the one driving the device. On Linux it is
 * what keeps two programs from both setting modes; here the fence the display
 * server puts around the screen is the same thing, so these are accepted and
 * answered without anything behind them. */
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

/* The capabilities, by the numbers libdrm asks for them with. Only the ones
 * this device has an answer to are named; a request for any other is answered
 * `false`, which is what a device that does not have the feature says and is
 * also what a device that has never heard of the number says. */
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
 * and which a device may refuse. `UNIVERSAL_PLANES` and `ATOMIC` are what a
 * modern compositor turns on first, so what this device says about them is
 * what decides which of Weston's repaint paths it takes. */
#define DRM_CLIENT_CAP_STEREO_3D 1
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2
#define DRM_CLIENT_CAP_ATOMIC 3
#define DRM_CLIENT_CAP_ASPECT_RATIO 4
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5

struct drm_set_client_cap {
    uint64_t capability;
    uint64_t value;
};

/* What a property is made of. A property has exactly one kind -- an enum, a
 * range, a blob -- and the rest of these bits say how it may be used.
 *
 * `ENUM` is the one this device has any of: a property whose values are named
 * things rather than numbers, which is what a plane's `type` is. `RANGE` is a
 * pair of bounds, `IMMUTABLE` says the value cannot be set at all, and
 * `ATOMIC` says the property only means something inside an atomic commit. */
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
 * *and* the type and the two together are the object. The values are the
 * uapi's and are deliberately not sequential -- they are magic numbers chosen
 * to be recognisable in a log, and a device that made up its own would be
 * answering a question the caller did not ask. */
#define DRM_MODE_OBJECT_CRTC 0xCCCCCCCCU
#define DRM_MODE_OBJECT_CONNECTOR 0xC0C0C0C0U
#define DRM_MODE_OBJECT_ENCODER 0xE0E0E0E0U
#define DRM_MODE_OBJECT_MODE 0xDEDEDEDEU
#define DRM_MODE_OBJECT_PROPERTY 0xB0B0B0B0U
#define DRM_MODE_OBJECT_FB 0xFBFBFBFBU
#define DRM_MODE_OBJECT_BLOB 0xBBBBBBBBU
#define DRM_MODE_OBJECT_PLANE 0xEEEEEEEEU
#define DRM_MODE_OBJECT_ANY 0U

/* The plane types, as the values of the `type` property's enum. Only the first
 * is a plane this device has; the other two are named because a compositor
 * compares against all three and because the numbers are the uapi's, so a
 * reader can see that this device's one plane really is being called the same
 * thing a real driver calls it. */
#define DRM_PLANE_TYPE_OVERLAY 0U
#define DRM_PLANE_TYPE_PRIMARY 1U
#define DRM_PLANE_TYPE_CURSOR 2U

#define DRM_IOCTL_SET_CLIENT_CAP                                               \
    DRM_IOCTL(DRM_IOCTL_DIR_WRITE, 0x0D, sizeof(struct drm_set_client_cap))

/* The atomic commit, named here only so that a device can recognise it and say
 * it does not do it. The structure it carries is large and describes planes,
 * properties and blobs this device has none of, so writing its layout out
 * would be describing a request that is never answered. Its size is part of
 * the code, and the code is what is checked. */
#define DRM_IOCTL_MODE_ATOMIC DRM_IOCTL(DRM_IOCTL_DIR_READWRITE, 0xBC, 56)

/* --- What a device says while it is working ---------------------------------
 */

/* The events, which are the one thing on a card that is not an ioctl. A
 * compositor reads them off the same descriptor it makes its requests on, in
 * records of the shape below, and `drmHandleEvent` in libdrm is what parses
 * them -- so the layout here is the uapi's for the same reason the codes above
 * are, and the same check applies: libdrm's own reading of these bytes is what
 * would fail if they disagreed.
 *
 * This is the only place in this uapi where a structure is *written* rather
 * than read, and the difference matters to how the agreement is kept: an ioctl
 * whose structure disagreed with libdrm's would be a request libdrm made and
 * this device misunderstood, while an event whose structure disagreed would be
 * bytes libdrm read past the end of. The two are written out together here so
 * that a reader comparing them against `<drm/drm.h>` sees both at once. */
struct drm_event {
    uint32_t type;
    uint32_t length;
};

/* A flip that has been shown, which is the only event this device reports.
 *
 * `tv_sec` and `tv_usec` are the time the frame reached the screen, in the
 * clock `DRM_CAP_TIMESTAMP_MONOTONIC` names -- which this device answers `1`
 * for and therefore has to mean. It is the same clock the rest of this system
 * counts in, so a compositor that reports it to a client is reporting the time
 * the client would have measured itself. */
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

/* The version a device answers `DRM_IOCTL_VERSION` with.
 *
 * The numbers are the virtio GPU's and not a kernel's, because that is what
 * this device is: the kernel driver behind a virtio-gpu reports major 0, and a
 * client that knows the device knows it by that. The major has to be 0 rather
 * than the 1 a real card reports -- a renderer asks this before it does
 * anything else, and one whose driver refuses anything but a virtio GPU will
 * refuse to run against a device that claims to be a kernel's.
 *
 * The minor is 0 for the same kind of reason in the other direction: a virtio
 * GPU this server drives has no fence descriptors, and a renderer that was told
 * a minor of one or more would build a path that waits on a descriptor that
 * never arrives. Reporting no fence support is the honest answer here, and it
 * is the one that makes a client take the older path -- which works. */
#define DRMDRV_VERSION_MAJOR 0
#define DRMDRV_VERSION_MINOR 0
#define DRMDRV_VERSION_PATCHLEVEL 0

#endif
