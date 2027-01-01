#ifndef AETHER_DISPLAY_H
#define AETHER_DISPLAY_H

#include <aether/ipc.h>
#include <aether/types.h>

#define AETHER_DISPLAY_VERSION 0x44490005U

/* How many values a request or a reply may carry. */
#define AETHER_DISPLAY_SLOTS 6U

/* Pixel formats, named by the four-character code the rest of the graphics
 * world names them by. */
#define AETHER_DISPLAY_FORMAT_XRGB8888 0x34325258U /* 'XR24' */
#define AETHER_DISPLAY_FORMAT_ARGB8888 0x34325241U /* 'AR24' */
#define AETHER_DISPLAY_FORMAT_XBGR8888 0x34324258U /* 'XB24' */
#define AETHER_DISPLAY_FORMAT_ABGR8888 0x34324241U /* 'AB24' */

/* What a connection is for. */
#define AETHER_DISPLAY_CONSOLE 0U
#define AETHER_DISPLAY_MASTER 1U
#define AETHER_DISPLAY_RENDER 2U

/* INFO and CONNECT return the output capabilities in argument 5. For
 * staged scanout the device reads a 2D backing buffer only on request, so
 * PRESENT may update the front buffer after its last transfer completed. */
#define AETHER_DISPLAY_STAGED_SCANOUT (1U << 0)
/* Temporary firmware scanout that yields to a native modesetting device. */
#define AETHER_DISPLAY_BOOT_FRAMEBUFFER (1U << 1)

enum aether_display_operation {
    AETHER_DISPLAY_CONNECT = 1,
    AETHER_DISPLAY_INFO,
    AETHER_DISPLAY_CREATE,
    AETHER_DISPLAY_DESTROY,
    /* Resource ID followed by visible width and height. Zero dimensions
     * select the full resource, and zero ID turns the scanout off. */
    AETHER_DISPLAY_SCANOUT,
    /* Resource ID and a rectangle in backing buffer pixels (x, y, w, h). */
    AETHER_DISPLAY_PRESENT,
    AETHER_DISPLAY_CLOSE,
    AETHER_DISPLAY_CAPSET,
    AETHER_DISPLAY_PARAMETER,
    AETHER_DISPLAY_RESOURCE,
    AETHER_DISPLAY_TRANSFER,
    AETHER_DISPLAY_SUBMIT,
    AETHER_DISPLAY_IMPORT,
    AETHER_DISPLAY_IDENTITY,
    /* Retain memory without attaching it to a renderer context. The reply
     * uses IMPORT's slots; DESTROY releases the connection's reference. */
    AETHER_DISPLAY_HOLD,
    AETHER_DISPLAY_RETIRE,
    AETHER_DISPLAY_BOOT_ACCESS,
    AETHER_DISPLAY_SELECT_RENDERER,
    AETHER_DISPLAY_ALLOCATE,
    /* A private one-way command queue. Its cookies number submissions
     * starting at one. The control session provides the ordered barriers. */
    AETHER_DISPLAY_STREAM,
    AETHER_DISPLAY_CAPTURE
};

/* The highest operation a request may name. */
#define AETHER_DISPLAY_OPERATION_MAX AETHER_DISPLAY_CAPTURE

/* What the device is, as the driver driving it describes it. */
#define AETHER_DISPLAY_NAME_MAX 32U
#define AETHER_DISPLAY_DATE_MAX 16U
#define AETHER_DISPLAY_TEXT_MAX 64U

struct aether_display_identity {
    char name[AETHER_DISPLAY_NAME_MAX];
    char date[AETHER_DISPLAY_DATE_MAX];
    char description[AETHER_DISPLAY_TEXT_MAX];
    uint16_t vendor;
    uint16_t device;
    uint16_t subsystem_vendor;
    uint16_t subsystem_device;
    uint16_t segment;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    /* Whether the seven fields above are where the device is, or are the
     * zeroes of a device that is not on a bus at all. */
    uint8_t pci;
    uint8_t revision;
    uint8_t reserved[2];
};

/* A 3D resource: the thing a renderer draws into and samples from, as against
 * the 2D buffer a scanout reads. */
struct aether_display_resource {
    uint32_t buffer;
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
    uint32_t reserved;
};

_Static_assert(sizeof(struct aether_display_resource) <=
                   AETHER_DISPLAY_SLOTS * sizeof(uint64_t),
               "a resource request has to fit the slots it travels in");

/* A buffer another program made, taken up by this one. */

/* The reply's slots, named so that the two ends cannot come to disagree about
 * which number is which. */
#define AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER 0U
#define AETHER_DISPLAY_IMPORT_SLOT_RESOURCE 1U
#define AETHER_DISPLAY_IMPORT_SLOT_SIZE 2U
#define AETHER_DISPLAY_IMPORT_SLOT_STRIDE 3U
#define AETHER_DISPLAY_IMPORT_SLOT_WIDTH 4U
#define AETHER_DISPLAY_IMPORT_SLOT_HEIGHT 5U

/* Which way a transfer copies. */
#define AETHER_DISPLAY_TO_HOST 0U
#define AETHER_DISPLAY_FROM_HOST 1U

/* A copy between a resource's memory and the renderer, over a box of it. */
struct aether_display_transfer {
    uint32_t buffer;
    uint32_t direction;
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
};

_Static_assert(sizeof(struct aether_display_transfer) <=
                   AETHER_DISPLAY_SLOTS * sizeof(uint64_t),
               "a transfer request has to fit the slots it travels in");

/* A stream of rendering commands handed to the renderer, in the buffer it was
 * built in. */
#define AETHER_DISPLAY_SUBMIT_FENCE 1U
/* APPEND promises consecutive ranges can be executed as one stream. Success
 * acknowledges queueing. Keep the bytes intact until the returned sequence
 * completes. DRAIN waits for earlier ranges without inserting a GPU fence. */
#define AETHER_DISPLAY_SUBMIT_APPEND 2U
#define AETHER_DISPLAY_SUBMIT_DRAIN 4U
/* After opening a stream, request its completion page with STREAM argument
 * zero set to PROGRESS. APPEND | FENCE completes at the device fence, even
 * if the range has no exported output. Only the driver uses the page as
 * output. Its scheduling decisions use the private stream counters. */
#define AETHER_DISPLAY_STREAM_PROGRESS 1U
struct aether_display_progress {
    _Atomic uint64_t completed;
    _Atomic int error;
    _Atomic uint32_t changed;
};

struct aether_display_submit {
    uint32_t buffer;
    uint32_t offset;
    uint32_t length;
    uint32_t flags;
    uint32_t timeline;
    /* A read of this exported image must wait for this stream. */
    uint32_t output;
};

_Static_assert(sizeof(struct aether_display_submit) <=
                   AETHER_DISPLAY_SLOTS * sizeof(uint64_t),
               "a submit request has to fit the slots it travels in");

/* Allocate memory belonging to the current renderer context. The token
 * identifies an allocation on the device. Zero requests new shared memory. */
#define AETHER_DISPLAY_MAPPABLE 1U
#define AETHER_DISPLAY_SHAREABLE 2U
struct aether_display_allocation {
    uint64_t token;
    uint64_t size;
    uint32_t flags;
};

/* The questions a program asks a machine about itself, numbered as the DRM uapi
 * numbers them, because these are that uapi's questions and a second set of
 * numbers for the same list would only be a place for the two to disagree. */
enum {
    /* Whether the machine has a renderer. */
    AETHER_DISPLAY_PARAM_3D_FEATURES = 1,
    /* Whether the machine's answer about its capset can be believed. */
    AETHER_DISPLAY_PARAM_CAPSET_QUERY_FIX = 2,
    /* Whether a resource may be made without the server having to find a range
       of the device's own memory for it. */
    AETHER_DISPLAY_PARAM_RESOURCE_BLOB = 3,
    /* Whether a resource's pixels may live in memory the host can see into.
     * Not yet, for the same reason. */
    AETHER_DISPLAY_PARAM_HOST_VISIBLE = 4,
    /* Whether a resource may be shared with another device. Not yet. */
    AETHER_DISPLAY_PARAM_CROSS_DEVICE = 5,
    /* Whether a client may have a context of its own, and it may: the answer is
       the context, made for the asking connection the first time it asks. */
    AETHER_DISPLAY_PARAM_CONTEXT_INIT = 6,
    /* Which of the numbered renderers the machine would accept, as a bit per
       identifier. */
    AETHER_DISPLAY_PARAM_SUPPORTED_CAPSET_IDS = 7
};

/* What the slots mean, per operation. */
struct aether_display_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t arguments[AETHER_DISPLAY_SLOTS];
};

/* Opens a connection: `reply` is the channel the answer is sent to, and `role`
 * selects a console, a display master or a render-only session. */
int aether_display_connect_for(aether_handle_t endpoint, aether_handle_t reply,
                               uint32_t role, uint64_t cookie,
                               uint64_t identity);
int aether_display_connect(aether_handle_t endpoint, aether_handle_t reply,
                           uint32_t role, uint64_t cookie);

/* Asks the connection for something. */
/* The same request with a memory object travelling alongside the numbers, which
 * is what an operation that names its subject by capability needs --
 * `AETHER_DISPLAY_IMPORT` is the one that does. */
int aether_display_request_memory(aether_handle_t session, uint32_t operation,
                                  aether_handle_t memory, uint64_t length,
                                  uint64_t cookie, const uint64_t *arguments);

int aether_display_request(aether_handle_t session, uint32_t operation,
                           uint64_t cookie, const uint64_t *arguments);

int aether_display_decode(const struct aether_completion *completion,
                          struct aether_display_control *control);

#endif
