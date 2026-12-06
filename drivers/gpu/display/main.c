/* The graphics service. */

#ifndef AETHER_SIMPLE_DISPLAY
#include "../virtio-gpu/cdev.h"
#endif
#include "device.h"
#include <aether/hashmap.h>
#include <aether/umalloc.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

#define TEXT_LIMIT 256U
#define CONNECTION_LIMIT 16U
#define RESOURCE_FIRST 1U

/* How many device contexts the server may have out at once, and which numbers
 * they may have. */
#define CONTEXT_LIMIT (CONNECTION_LIMIT + 1U)

/* The next resource number to hand out. */
static uint32_t next_resource = RESOURCE_FIRST;
#define RESPONSE_TIMEOUT_NS INT64_C(1000000000)
/* How long the server sleeps while a command is out before looking at the
 * device again. */
#define COMMAND_POLL_NS INT64_C(100000)
/* How long a device that answers "busy" is asked again for. */
#define BUSY_RETRY_NS INT64_C(1000000000)

/* Where a parked request has got to. */
enum stage {
    STAGE_IDLE,
    STAGE_TRANSFER,
    STAGE_FLUSH,
    STAGE_SCANOUT,
    STAGE_RENDER,
    STAGE_RESOURCE
};

/* A buffer is one 2D resource and the memory behind it. */
struct buffer {
    struct buffer *next;
    struct buffer *previous;
    struct buffer *retired_next;
    bool creating;
    bool used;
    uint32_t resource;
    /* The 3D resource made over this buffer's memory, and the extent it was
     * made with -- what a transfer may name. */
    uint32_t resource3d;
    uint32_t width3d;
    uint32_t height3d;
    uint32_t depth3d;
    /* The 2D resource's extent and the memory's layout: four bytes a pixel,
     * `stride` bytes a row, `height` rows. */
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    size_t size;
    aether_handle_t memory;
    uint64_t address;
    size_t references;
};

struct buffer_reference {
    struct buffer_reference *next, *previous;
    struct buffer *buffer;
};

struct connection {
    bool active;
    struct uhashmap buffers;
    struct buffer_reference *references;
    bool master;
    bool closing;
    bool boot_suspended;
    /* The device context this connection's renderer objects live in, or zero
     * when it has not asked for one. */
    uint32_t context;
    /* Which program this connection belongs to, in the caller's own words --
     * the identifier the kernel gives a program, sent with the connection. */
    uint64_t identity;
    aether_handle_t queue;
    aether_handle_t channel;
    aether_handle_t reply;
    uintptr_t mapping;
    /* The request being served, its answer, and how far a parked one has got.
     */
    enum stage stage;
    bool responding;
    struct aether_message response;
    uint32_t operation;
    int last_status;
    /* What a parked present is showing, kept because the second half of it is
     * submitted from the answer to the first. */
    uint32_t buffer;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    /* The buffer a parked scanout is about to point the screen at, and NULL
     * when the request being parked is a present. */
    const struct buffer *scanout;
    struct buffer *pending_buffer;
    uint32_t pending_resource;
    struct aether_display_resource pending_settings;
    int64_t deadline;
};

/* One program's device context, and how many of its connections are using it.
 */
struct program_context {
    bool used;
    uint64_t identity;
    uint32_t context;
    uint32_t connections;
};

struct display {
    struct display_device device;
    uint32_t output;
    aether_handle_t endpoint;
    aether_handle_t queue;
    aether_handle_t channel;
    uintptr_t mapping;
    bool registered;
    bool retiring;
    size_t boot_holds;
    uint32_t width;
    uint32_t height;
    /* Which connection owns the screen, as an index plus one, so that zero
     * means nobody -- and a zeroed connection means the same thing. */
    unsigned int master;
    /* The resource the device is scanning out, so that giving a buffer back can
     * take the screen off it first. */
    uint32_t scanout;
    /* What the device says its renderer is, once it has been asked. */
    struct display_renderer renderer;
    struct buffer *buffers;
    struct uhashmap identifiers;
    struct uhashmap addresses;
    struct connection connections[CONNECTION_LIMIT];
    /* Which device context numbers are out, as a bit per number in
     * `CONTEXT_LIMIT`. */
    uint32_t contexts;
    /* The contexts programs share between their connections, one row per
     * program that has asked for one, with how many of its connections are
     * using it. */
    struct program_context programs[CONTEXT_LIMIT];
};

static struct display display;
static struct buffer *boot_buffer;
static struct buffer *retired_buffers;
static uint64_t frame_budget;

/* --- Saying what happened ------------------------------------------------ */

/* Text and numbers, which is all this driver has to say. */
static void log_text(enum aether_log_level level, const char *text,
                     size_t length) {
    (void)aether_log_print(level, text, length);
}

static size_t put_text(char *out, size_t at, const char *text) {
    size_t length = strlen(text);
    memcpy(out + at, text, length);
    return at + length;
}

static size_t put_decimal(char *out, size_t at, uint64_t value) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value != 0);
    while (count != 0)
        out[at++] = digits[--count];
    return at;
}

static void log_value(const char *name, uint64_t value) {
    char line[TEXT_LIMIT];
    size_t at = put_text(line, 0, "display: ");
    at = put_text(line, at, name);
    at = put_decimal(line, at, value);
    line[at++] = '\n';
    log_text(AETHER_LOG_INFO, line, at);
}

/* A step that did not finish, said out loud with the code it stopped on. */
static void log_failure(const char *step, int result) {
    char line[TEXT_LIMIT];
    size_t at = put_text(line, 0, "display: ");
    at = put_text(line, at, step);
    at = put_text(line, at, " failed (");
    if (result < 0)
        at = put_text(line, at, "-");
    at = put_decimal(
        line, at, (uint64_t)(result < 0 ? -(int64_t)result : (int64_t)result));
    at = put_text(line, at, ")\n");
    log_text(AETHER_LOG_ERROR, line, at);
}

/* Gives a buffer row back, pixels and all. */
static void destroy_buffer(struct buffer *buffer);

#define CONTEXT_FIRST 1U

/* Ask the device for a context with a number, and answer with that number or
 * with zero. */
static uint32_t make_context(uint32_t number) {
    return display_device_context_create(&display.device, number) == AETHER_OK
               ? number
               : 0;
}

/* Give a context back, and with it every object made in it. */
static void drop_context(uint32_t number) {
    if (number == 0)
        return;
    (void)display_device_context_destroy(&display.device, number);
    display.contexts &= ~(UINT32_C(1) << (number - 1U));
}

/* The context this connection renders in, taken from the device the first time
 * it is asked for and kept until the connection closes. */
/* A context on a number nobody has, or zero when there is none to be had. */
static uint32_t take_context(void) {
    for (uint32_t number = CONTEXT_FIRST; number < CONTEXT_LIMIT; ++number) {
        uint32_t bit = UINT32_C(1) << (number - 1U);
        if ((display.contexts & bit) != 0)
            continue;
        display.contexts |= bit;
        uint32_t made = make_context(number);
        if (made == 0)
            display.contexts &= ~bit;
        return made;
    }
    return 0;
}

static uint32_t ensure_context(struct connection *connection) {
    if (connection->context != 0)
        return connection->context;
    /* A program that has one already: this is a second connection of its own,
     * and what it is here for is that program's objects. */
    if (connection->identity != 0) {
        for (unsigned int index = 0; index < CONTEXT_LIMIT; ++index) {
            if (!display.programs[index].used ||
                display.programs[index].identity != connection->identity)
                continue;
            ++display.programs[index].connections;
            connection->context = display.programs[index].context;
            return connection->context;
        }
    }
    uint32_t made = take_context();
    if (made == 0)
        return 0;
    connection->context = made;
    if (connection->identity == 0)
        return made;
    /* A program that has none yet: its first connection to ask for one is the
     * one that names it. */
    for (unsigned int index = 0; index < CONTEXT_LIMIT; ++index) {
        if (display.programs[index].used)
            continue;
        display.programs[index] =
            (struct program_context){.used = true,
                                     .identity = connection->identity,
                                     .context = made,
                                     .connections = 1};
        break;
    }
    return made;
}

static struct buffer *allocate_buffer(void) {
    size_t count = display.identifiers.count + 1;
    if (!uhashmap_reserve(&display.identifiers, count) ||
        !uhashmap_reserve(&display.addresses, count))
        return NULL;
    return ucalloc(1, sizeof(struct buffer));
}

static void publish_buffer(struct buffer *buffer) {
    (void)uhashmap_put(&display.identifiers, buffer->resource, buffer);
    if (buffer->address != 0)
        (void)uhashmap_put(&display.addresses, buffer->address, buffer);
    buffer->next = display.buffers;
    if (buffer->next != NULL)
        buffer->next->previous = buffer;
    display.buffers = buffer;
}

/* Each open display connection holds one reference per buffer. */
static int retain_buffer(struct connection *connection, struct buffer *buffer) {
    if (uhashmap_get(&connection->buffers, buffer->resource) != NULL)
        return AETHER_OK;
    if (buffer->references == SIZE_MAX ||
        !uhashmap_reserve(&connection->buffers, connection->buffers.count + 1))
        return AETHER_NO_MEMORY;
    struct buffer_reference *reference = ucalloc(1, sizeof(*reference));
    if (reference == NULL)
        return AETHER_NO_MEMORY;
    reference->buffer = buffer;
    reference->next = connection->references;
    if (reference->next != NULL)
        reference->next->previous = reference;
    connection->references = reference;
    (void)uhashmap_put(&connection->buffers, buffer->resource, reference);
    ++buffer->references;
    return AETHER_OK;
}

/* Completion callbacks only retire buffers; the service loop destroys them. */
static void put_buffer(struct buffer *buffer) {
    if (--buffer->references != 0)
        return;
    (void)uhashmap_remove(&display.identifiers, buffer->resource);
    if (buffer->address != 0)
        (void)uhashmap_remove(&display.addresses, buffer->address);
    buffer->retired_next = retired_buffers;
    retired_buffers = buffer;
}

static void release_buffer(struct connection *connection,
                           struct buffer_reference *reference) {
    struct buffer *buffer = reference->buffer;
    (void)uhashmap_remove(&connection->buffers, buffer->resource);
    if (reference->previous != NULL)
        reference->previous->next = reference->next;
    else
        connection->references = reference->next;
    if (reference->next != NULL)
        reference->next->previous = reference->previous;
    ufree(reference);
    put_buffer(buffer);
}

/* Drop this connection's buffer references before releasing its renderer
 * context. Other connections retain their buffers independently. */
static void release_context(struct connection *connection) {
    uint32_t context = connection->context;
    connection->context = 0;
    while (connection->references != NULL)
        release_buffer(connection, connection->references);
    uhashmap_destroy(&connection->buffers);
    if (context == 0) {
        return;
    }
    if (connection->identity != 0) {
        for (unsigned int index = 0; index < CONTEXT_LIMIT; ++index) {
            if (!display.programs[index].used ||
                display.programs[index].identity != connection->identity ||
                display.programs[index].context != context)
                continue;
            if (--display.programs[index].connections == 0) {
                display.programs[index] = (struct program_context){0};
                drop_context(context);
            }
            return;
        }
    }
    drop_context(context);
}

static int query_display(void) {
    for (uint32_t output = 0; output < display.device.info.outputs; ++output) {
        struct display_mode mode;
        int result = display_device_mode(&display.device, output, &mode);
        if (result != AETHER_OK)
            return result;
        if (!mode.enabled)
            continue;
        display.output = output;
        display.width = mode.width;
        display.height = mode.height;
        /* Keep the console usable on machines whose entire RAM is only a few
         * full-sized frames. Larger machines retain the device's full mode. */
        while (frame_budget != 0 &&
               (uint64_t)display.width * display.height * 4 > frame_budget &&
               display.width > 1 && display.height > 1) {
            display.width = (display.width + 1) / 2;
            display.height = (display.height + 1) / 2;
        }
        return mode.width != 0 && mode.height != 0 ? AETHER_OK : AETHER_FAULT;
    }
    return AETHER_NOT_FOUND;
}

/* The buffer a resource number names, found by looking for the number rather
 * than by working out where it would be. */
static struct buffer *find_buffer(uint32_t identifier) {
    return uhashmap_get(&display.identifiers, identifier);
}

/* The buffer a piece of the device's memory is, which is the lookup an import
 * needs and no other operation does. */
static struct buffer *find_buffer_at(uint64_t address) {
    return address != 0 ? uhashmap_get(&display.addresses, address) : NULL;
}

/* The bytes a buffer takes, rounded up to whole pages. */
/* Up to the next page, which is the granularity a memory object is made in and
 * mapped in: a length that is not a whole number of pages is one the kernel
 * refuses, and the refusal names the length rather than the reason. */
static size_t round_to_page(size_t size) {
    return (size + AETHER_PAGE_SIZE - 1U) & ~(size_t)(AETHER_PAGE_SIZE - 1U);
}

static size_t rounded_size(uint32_t stride, uint32_t height) {
    return round_to_page((size_t)stride * height);
}

/* Fold linear renderer allocations into a surface the selected backend can
 * address, while retaining the original extent for renderer transfers. */
static bool fold_shape(uint32_t *width, uint32_t *height) {
    while (*width > display.device.info.max_buffer_width) {
        *width = *width / 2U + *width % 2U;
        if (*height > display.device.info.max_buffer_height / 2U)
            return false;
        *height *= 2U;
    }
    return *height <= display.device.info.max_buffer_height;
}

static int attach_backing(uint32_t resource, uint32_t context,
                          aether_handle_t memory, size_t size) {
    return display_device_backing(&display.device, resource, context, memory,
                                  size);
}

static void unref_resource(uint32_t resource) {
    (void)display_device_destroy(&display.device, resource);
}

static int create_buffer(uint32_t width, uint32_t height, uint32_t format,
                         uint64_t minimum_size, struct buffer *out) {
    if (width == 0 || height == 0)
        return AETHER_NOT_SUPPORTED;
    if (minimum_size > SIZE_MAX - (AETHER_PAGE_SIZE - 1U))
        return AETHER_INVALID;
    /* The number is taken from the allocation rather than derived from where
     * the buffer ended up: the caller has already chosen the slot, and the two
     * are not the same question. */
    uint32_t resource = next_resource++;
    /* What the device is told, which is the caller's shape unless the caller's
     * is one it will refuse. See `fold_shape`. */
    uint32_t device_width = width;
    uint32_t device_height = height;
    if (!fold_shape(&device_width, &device_height))
        return AETHER_LIMIT;
    int result = display_device_create_2d(&display.device, resource, format,
                                          device_width, device_height);
    if (result != AETHER_OK)
        return result;
    /* Four bytes a pixel is what every format this driver makes is, so the
     * stride is the width in bytes and there is no padding to leave. */
    uint32_t stride = device_width * 4U;
    size_t size = rounded_size(stride, device_height);
    if (minimum_size > size)
        size = round_to_page((size_t)minimum_size);
    /* Pixels are the one allocation that is not read by address: the device is
     * handed a list of the runs it is made of and reads them as one array, so a
     * screenful does not have to be one block of physical memory. */
    int64_t memory = display_device_memory(&display.device, size, false);
    if (memory < 0) {
        unref_resource(resource);
        return (int)memory;
    }
    aether_handle_t handle = (aether_handle_t)memory;
    struct aether_dma_info info = {0};
    result = display.device.info.boot_framebuffer
                 ? AETHER_OK
                 : aether_dma_info(handle, &info);
    if (result != AETHER_OK) {
        unref_resource(resource);
        (void)aether_destroy_handle(handle);
        return result;
    }
    /* The backing is a *list*: one entry for every run the memory is made of,
     * which is one entry for an object the machine could find in one piece and
     * more than one for a screenful it could not. */
    result = attach_backing(resource, 0, handle, size);
    if (result != AETHER_OK) {
        unref_resource(resource);
        (void)aether_destroy_handle(handle);
        return result;
    }
    *out = (struct buffer){.used = true,
                           .resource = resource,
                           .width = device_width,
                           .height = device_height,
                           .stride = stride,
                           .format = format,
                           .size = size,
                           .memory = handle,
                           .address = info.address};
    publish_buffer(out);
    return AETHER_OK;
}

static void answer(struct connection *connection, int result,
                   const uint64_t *arguments);

static void resource_created(void *opaque, int result) {
    struct connection *connection = opaque;
    struct buffer *buffer = connection->pending_buffer;
    uint64_t out[AETHER_DISPLAY_SLOTS] = {connection->pending_resource};
    if (result == AETHER_OK) {
        buffer->resource3d = connection->pending_resource;
        buffer->width3d = connection->pending_settings.width;
        buffer->height3d = connection->pending_settings.height;
        buffer->depth3d = connection->pending_settings.depth;
    }
    buffer->creating = false;
    connection->pending_buffer = NULL;
    connection->stage = STAGE_IDLE;
    answer(connection, result, result == AETHER_OK ? out : NULL);
    put_buffer(buffer);
}

/* Keep the buffer alive while the device creates and attaches its resource. */
static int create_resource_3d(struct connection *connection,
                              struct buffer *buffer, uint32_t context,
                              const struct aether_display_resource *settings) {
    if (buffer->memory == 0 || buffer->size == 0 || settings->width == 0 ||
        settings->height == 0)
        return AETHER_INVALID;
    if (context == 0)
        return AETHER_NOT_SUPPORTED;
    if (buffer->creating)
        return AETHER_BUSY;
    if (buffer->resource3d != 0)
        return AETHER_INVALID;
    if (buffer->references == SIZE_MAX)
        return AETHER_LIMIT;
    buffer->creating = true;
    connection->pending_resource = next_resource++;
    connection->pending_settings = *settings;
    connection->pending_buffer = buffer;
    connection->stage = STAGE_RESOURCE;
    ++buffer->references;
    int result = display_device_create_3d(
        &display.device, context, connection->pending_resource, settings,
        buffer->memory, buffer->size, resource_created, connection);
    if (result != AETHER_OK) {
        --buffer->references;
        buffer->creating = false;
        connection->pending_buffer = NULL;
        connection->stage = STAGE_IDLE;
    }
    return result;
}

static void answer(struct connection *connection, int result,
                   const uint64_t *arguments);

static void render_done(void *context, int result) {
    struct connection *connection = context;
    connection->stage = STAGE_IDLE;
    answer(connection, result, NULL);
}

static void resource_imported(void *opaque, int result) {
    struct connection *connection = opaque;
    struct buffer *buffer = connection->pending_buffer;
    uint64_t out[AETHER_DISPLAY_SLOTS] = {0};
    if (result == AETHER_OK) {
        out[AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER] = buffer->resource;
        out[AETHER_DISPLAY_IMPORT_SLOT_RESOURCE] = buffer->resource3d;
        out[AETHER_DISPLAY_IMPORT_SLOT_SIZE] = buffer->size;
        out[AETHER_DISPLAY_IMPORT_SLOT_STRIDE] = buffer->stride;
        out[AETHER_DISPLAY_IMPORT_SLOT_WIDTH] = buffer->width;
        out[AETHER_DISPLAY_IMPORT_SLOT_HEIGHT] = buffer->height;
    } else {
        release_buffer(connection,
                       uhashmap_get(&connection->buffers, buffer->resource));
    }
    connection->pending_buffer = NULL;
    connection->stage = STAGE_IDLE;
    answer(connection, result, result == AETHER_OK ? out : NULL);
}

/* A box of a resource copied between the renderer and the memory under it. */
static int transfer_box(struct connection *connection,
                        const struct buffer *buffer,
                        const struct aether_display_transfer *settings) {
    if (buffer->resource3d == 0)
        return AETHER_NOT_FOUND;
    if (settings->direction != AETHER_DISPLAY_TO_HOST &&
        settings->direction != AETHER_DISPLAY_FROM_HOST)
        return AETHER_INVALID;
    if (settings->w == 0 || settings->h == 0 || settings->d == 0)
        return AETHER_INVALID;
    /* Written so that nothing can wrap: each extent is compared against the
     * resource first and only then subtracted from it. */
    if (settings->w > buffer->width3d ||
        settings->x > buffer->width3d - settings->w)
        return AETHER_INVALID;
    if (settings->h > buffer->height3d ||
        settings->y > buffer->height3d - settings->h)
        return AETHER_INVALID;
    if (settings->d > buffer->depth3d ||
        settings->z > buffer->depth3d - settings->d)
        return AETHER_INVALID;
    connection->stage = STAGE_RENDER;
    int result = display_device_transfer(
        &display.device, buffer->resource3d, settings, settings->stride,
        settings->layer_stride, render_done, connection);
    if (result != AETHER_OK)
        connection->stage = STAGE_IDLE;
    return result;
}

/* The device reads the client's stream directly through a descriptor chain. */
static int submit_stream(struct connection *connection,
                         const struct buffer *buffer, uint32_t context,
                         const struct aether_display_submit *settings) {
    if (buffer->resource3d == 0)
        return AETHER_NOT_FOUND;
    /* A stream is drawn with the objects of a context, so it is submitted to
     * one: the resource the client built it for was made in this connection's
     * context, and a command stream naming another context's resource would be
     * about handles this context has never seen. */
    if (context == 0)
        return AETHER_NOT_SUPPORTED;
    if (settings->length == 0 || (settings->length & 3U) != 0 ||
        (settings->offset & 3U) != 0)
        return AETHER_INVALID;
    if (settings->offset > buffer->size ||
        settings->length > buffer->size - settings->offset)
        return AETHER_INVALID;
    if (settings->length > display.device.info.max_stream_bytes)
        return AETHER_LIMIT;
    connection->stage = STAGE_RENDER;
    int result = display_device_submit(&display.device, context, buffer->memory,
                                       settings->offset, settings->length,
                                       render_done, connection);
    if (result != AETHER_OK)
        connection->stage = STAGE_IDLE;
    return result;
}

static int set_scanout(struct buffer *buffer);

/* Which of a buffer's resources the device is to be given. */
static uint32_t scanout_resource(const struct buffer *buffer) {
    return buffer->resource3d != 0 ? buffer->resource3d : buffer->resource;
}

/* The extent a buffer is named with when it is named as a frame, which is the
 * extent of the resource `scanout_resource` chose. */
static void frame_extent(const struct buffer *buffer, uint32_t *width,
                         uint32_t *height) {
    if (buffer->resource3d != 0) {
        *width = buffer->width3d;
        *height = buffer->height3d;
        return;
    }
    *width = buffer->width;
    *height = buffer->height;
}

static void destroy_buffer(struct buffer *buffer) {
    /* The screen first, if this is what it is showing. */
    if (display.scanout == scanout_resource(buffer)) {
        (void)set_scanout(NULL);
        display.scanout = 0;
    }
    if (buffer->resource3d != 0)
        unref_resource(buffer->resource3d);
    unref_resource(buffer->resource);
    (void)aether_destroy_handle(buffer->memory);
    (void)uhashmap_remove(&display.identifiers, buffer->resource);
    if (buffer->address != 0)
        (void)uhashmap_remove(&display.addresses, buffer->address);
    if (buffer->previous != NULL)
        buffer->previous->next = buffer->next;
    else
        display.buffers = buffer->next;
    if (buffer->next != NULL)
        buffer->next->previous = buffer->previous;
    ufree(buffer);
}

static void collect_buffers(void) {
    while (retired_buffers != NULL) {
        struct buffer *buffer = retired_buffers;
        retired_buffers = buffer->retired_next;
        destroy_buffer(buffer);
    }
}

/* Hands the device everything written into a buffer and asks it to show it. */
/* Both of these are defined below, in the order the file reads rather than in
 * the order the calls run: a present is finished by the device calling back
 * into the server, and what it calls is the same answer any other request gets.
 */
static void present_done(void *context, int result);
static void answer(struct connection *connection, int result,
                   const uint64_t *arguments);

static int sync_pixels(struct buffer *buffer, size_t offset, size_t size) {
    if (display.device.info.boot_framebuffer)
        return AETHER_OK;
    return aether_dma_sync(buffer->memory, offset, size, AETHER_DMA_TO_DEVICE);
}

static int start_present(struct connection *connection, struct buffer *buffer,
                         uint32_t x, uint32_t y, uint32_t width,
                         uint32_t height) {
    size_t offset = (size_t)y * buffer->stride + (size_t)x * 4U;
    size_t length = (size_t)(height - 1U) * buffer->stride + (size_t)width * 4U;
    int result = sync_pixels(buffer, offset, length);
    if (result != AETHER_OK)
        return result;
    connection->buffer = buffer->resource;
    connection->x = x;
    connection->y = y;
    connection->width = width;
    connection->height = height;
    struct display_rect rect = {
        .x = x, .y = y, .width = width, .height = height};
    connection->stage = STAGE_TRANSFER;
    result = display_device_upload(&display.device, buffer->resource, &rect,
                                   offset, present_done, connection);
    if (result != AETHER_OK)
        connection->stage = STAGE_IDLE;
    return result;
}

/* Points the screen at a buffer, having first handed the device its pixels. */
static int start_scanout(struct connection *connection, struct buffer *buffer,
                         uint64_t width, uint64_t height) {
    uint32_t resource = scanout_resource(buffer);
    struct display_rect rect = {0};
    frame_extent(buffer, &rect.width, &rect.height);
    if (width != 0 || height != 0) {
        if (width == 0 || height == 0 || width > rect.width ||
            height > rect.height)
            return AETHER_INVALID;
        rect.width = (uint32_t)width;
        rect.height = (uint32_t)height;
    }
    connection->width = rect.width;
    connection->height = rect.height;
    connection->scanout = buffer;
    int result;
    if (buffer->resource3d != 0) {
        connection->stage = STAGE_SCANOUT;
        result =
            display_device_scanout(&display.device, display.output, resource,
                                   &rect, present_done, connection);
    } else {
        size_t length = (size_t)(rect.height - 1U) * buffer->stride +
                        (size_t)rect.width * 4U;
        result = sync_pixels(buffer, 0, length);
        if (result == AETHER_OK) {
            connection->stage = STAGE_TRANSFER;
            result = display_device_upload(&display.device, resource, &rect, 0,
                                           present_done, connection);
        }
    }
    if (result != AETHER_OK) {
        connection->stage = STAGE_IDLE;
        connection->scanout = NULL;
    }
    return result;
}

/* The device has finished one half of a parked request. */
static void present_done(void *context, int result) {
    struct connection *connection = context;
    struct display_rect rect = {.width = connection->width,
                                .height = connection->height};
    if (result == AETHER_OK && connection->stage == STAGE_SCANOUT) {
        const struct buffer *scanning = connection->scanout;
        display.scanout = scanout_resource(scanning);
        connection->stage = STAGE_FLUSH;
        result = display_device_flush(&display.device, display.scanout, &rect,
                                      present_done, connection);
        if (result == AETHER_OK)
            return;
    } else if (result == AETHER_OK && connection->stage == STAGE_TRANSFER) {
        if (connection->scanout != NULL) {
            connection->stage = STAGE_SCANOUT;
            result = display_device_scanout(&display.device, display.output,
                                            connection->scanout->resource,
                                            &rect, present_done, connection);
        } else {
            rect.x = connection->x;
            rect.y = connection->y;
            connection->stage = STAGE_FLUSH;
            result = display_device_flush(&display.device, connection->buffer,
                                          &rect, present_done, connection);
        }
        if (result == AETHER_OK)
            return;
    }
    connection->scanout = NULL;
    connection->stage = STAGE_IDLE;
    answer(connection, result, NULL);
}

/* Runs a present to completion, which is what the bring-up check does while
 * there is still no main loop to park it in. */
static int run_present(struct connection *connection, struct buffer *buffer,
                       uint32_t x, uint32_t y, uint32_t width,
                       uint32_t height) {
    int result = start_present(connection, buffer, x, y, width, height);
    if (result != AETHER_OK)
        return result;
    while (connection->stage != STAGE_IDLE) {
        result = display_device_poll(&display.device);
        if (result != AETHER_OK)
            return result;
        (void)aether_yield();
    }
    return connection->last_status;
}

/* `set_scanout` is the bring-up's and the dark screen's, and both are about a
 * buffer the server itself made: the self-check's frame is written by the CPU
 * and has no renderer's resource, so the choice `scanout_resource` makes is the
 * same answer it gives the first kind of buffer above. */
static int set_scanout(struct buffer *buffer) {
    struct display_rect rect = {0};
    if (buffer != NULL)
        frame_extent(buffer, &rect.width, &rect.height);
    return display_device_scanout(&display.device, display.output,
                                  buffer != NULL ? scanout_resource(buffer) : 0,
                                  &rect, NULL, NULL);
}

/* --- Bring-up ------------------------------------------------------------- */

/* Enumerate catalog records; backend selection and safe probing belong to
 * display_device_open(), not to the service's connection policy. */
static int scan_bus(const struct aether_bootstrap *bootstrap) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &info, sizeof(info));
        if (copied == 0)
            return AETHER_NOT_FOUND;
        if (copied != sizeof(info))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        int result =
            display_device_open(&display.device, bootstrap->devices, &info);
        if (result == AETHER_NOT_FOUND)
            continue;
        if (result != AETHER_OK)
            return result;
        display.renderer = display.device.info.renderer;
        if (display.renderer.present) {
            if (make_context(CONTEXT_FIRST) != 0)
                display.contexts |= UINT32_C(1) << (CONTEXT_FIRST - 1U);
            else
                display.renderer.present = false;
        }
        return AETHER_OK;
    }
}

/* Walks the bus until it finds the GPU, or until the machine is out of devices.
 */
static int bring_up(const struct aether_bootstrap *bootstrap) {
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + BUSY_RETRY_NS;
    for (;;) {
        int result = scan_bus(bootstrap);
        if (result != AETHER_BUSY ||
            aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result;
        (void)aether_yield();
    }
}

/* What the driver does before it has a client: it drives the whole path once,
 * on a buffer of its own, so that a device which is wired up but not working
 * says so at boot rather than at the first frame. */
static int self_check(void) {
    struct buffer *buffer = allocate_buffer();
    if (buffer == NULL) {
        log_failure("no buffer was free for the first frame", AETHER_LIMIT);
        return AETHER_LIMIT;
    }
    int result = create_buffer(display.width, display.height,
                               AETHER_DISPLAY_FORMAT_XRGB8888, 0, buffer);
    if (result != AETHER_OK) {
        log_failure("creating the first buffer", result);
        ufree(buffer);
        return result;
    }
    /* The server does not need the pixels, only the address the device reads
     * them from, so the pattern is written through a mapping that is dropped
     * again as soon as it has been written. */
    int64_t mapped = aether_map_any(0, buffer->memory, 0, buffer->size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped < 0) {
        log_failure("mapping the first buffer", (int)mapped);
        return (int)mapped;
    }
    uint8_t *pixels = (void *)(uintptr_t)mapped;
    uint32_t checksum = 2166136261U;
    for (uint32_t row = 0; row < buffer->height; ++row) {
        uint8_t *line = pixels + (size_t)row * buffer->stride;
        for (uint32_t column = 0; column < buffer->width; ++column) {
            uint8_t red = (uint8_t)(column * 255U / (buffer->width - 1U));
            uint8_t green = (uint8_t)(row * 255U / (buffer->height - 1U));
            uint8_t blue = (uint8_t)((column ^ row) & 0xFFU);
            line[column * 4U + 0U] = blue;
            line[column * 4U + 1U] = green;
            line[column * 4U + 2U] = red;
            line[column * 4U + 3U] = 0U;
            checksum = (checksum ^ red) * 16777619U;
            checksum = (checksum ^ green) * 16777619U;
            checksum = (checksum ^ blue) * 16777619U;
        }
    }
    (void)aether_unmap(0, (uintptr_t)mapped, buffer->size);
    result = set_scanout(buffer);
    if (result != AETHER_OK) {
        log_failure("setting the scanout to the first buffer", result);
        return result;
    }
    struct connection scratch = {0};
    result = run_present(&scratch, buffer, 0, 0, buffer->width, buffer->height);
    if (result != AETHER_OK) {
        log_failure("presenting the first frame", result);
        return result;
    }
    log_value("width ", display.width);
    log_value("height ", display.height);
    log_value("pattern ", checksum);
    display.scanout = buffer->resource;
    boot_buffer = buffer;
    return AETHER_OK;
}

static void build_identity(struct aether_display_identity *identity) {
    *identity = display.device.info.identity;
}

/* --- Serving -------------------------------------------------------------- */

static unsigned int connection_number(const struct connection *connection) {
    return (unsigned int)(connection - display.connections) + 1U;
}

static void answer(struct connection *connection, int result,
                   const uint64_t *arguments) {
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation = connection->operation,
                                             .status = result};
    for (unsigned int index = 0; index < AETHER_DISPLAY_SLOTS; ++index)
        control.arguments[index] = arguments != NULL ? arguments[index] : 0;
    connection->last_status = result;
    memcpy(connection->response.control, &control, sizeof(control));
    connection->response.control_length = sizeof(control);
    connection->responding = true;
    connection->deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT_NS;
}

static int set_boot_access(struct connection *connection, bool enable) {
    if (display.retiring)
        return AETHER_CLOSED;
    if (!display.device.info.boot_framebuffer || connection->master)
        return AETHER_NOT_SUPPORTED;
    if (connection->boot_suspended == !enable)
        return AETHER_OK;
    if (!enable && display.boot_holds == SIZE_MAX)
        return AETHER_LIMIT;
    if ((!enable && display.boot_holds == 0) ||
        (enable && display.boot_holds == 1)) {
        int result = display_device_boot_access(&display.device, enable);
        if (result != AETHER_OK)
            return result;
    }
    connection->boot_suspended = !enable;
    if (enable)
        --display.boot_holds;
    else
        ++display.boot_holds;
    return AETHER_OK;
}

static void close_connection(struct connection *connection) {
    if (connection->boot_suspended && --display.boot_holds == 0 &&
        !display.retiring)
        (void)display_device_boot_access(&display.device, true);
    if (display.master == connection_number(connection))
        display.master = 0;
    /* The connection gives up its claim on its program's context, and the
     * context itself goes with the last claim -- taking everything made in it,
     * with one command to the device rather than an enumeration of a renderer's
     * objects. */
    release_context(connection);
    if (connection->mapping != 0) {
        const struct aether_queue_header *header = (void *)connection->mapping;
        (void)aether_unmap(0, connection->mapping, header->mapping_size);
    }
    if (connection->channel != 0)
        (void)aether_destroy_handle(connection->channel);
    if (connection->queue != 0)
        (void)aether_destroy_handle(connection->queue);
    if (connection->reply != 0)
        (void)aether_destroy_handle(connection->reply);
    *connection = (struct connection){0};
}

static void create_connection(aether_handle_t reply, uint32_t role,
                              uint64_t cookie, uint64_t identity) {
    unsigned int index = 0;
    while (index < CONNECTION_LIMIT && display.connections[index].active)
        ++index;
    int result = AETHER_OK;
    struct connection *connection = NULL;
    if (index == CONNECTION_LIMIT) {
        result = AETHER_LIMIT;
    } else {
        connection = &display.connections[index];
        *connection =
            (struct connection){.active = true,
                                .reply = reply,
                                .master = role == AETHER_DISPLAY_MASTER,
                                .identity = identity,
                                .operation = AETHER_DISPLAY_CONNECT,
                                .response = {.cookie = cookie}};
        int64_t handle = aether_queue_create(16);
        result = handle < 0 ? (int)handle : AETHER_OK;
        if (result == AETHER_OK) {
            connection->queue = (uint64_t)handle;
            int64_t address = aether_queue_map(connection->queue, 0, 0);
            result = address < 0 ? (int)address : AETHER_OK;
            if (result == AETHER_OK)
                connection->mapping = (uintptr_t)address;
        }
        if (result == AETHER_OK) {
            handle = aether_channel_create(connection->queue);
            result = handle < 0 ? (int)handle : AETHER_OK;
            if (result == AETHER_OK) {
                connection->channel = (uint64_t)handle;
                connection->response.capability = (uint64_t)handle;
                connection->response.rights = AMBUS_CHANNEL_RIGHTS;
            }
        }
        connection->closing = result != AETHER_OK;
    }
    if (result != AETHER_OK) {
        /* The client is told on the channel it offered, because the one this
         * server would have answered on is the one that could not be made. */
        struct aether_display_control failure = {
            .version = AETHER_DISPLAY_VERSION,
            .operation = AETHER_DISPLAY_CONNECT,
            .status = result};
        struct aether_message response = {.cookie = cookie,
                                          .control_length = sizeof(failure)};
        memcpy(response.control, &failure, sizeof(failure));
        (void)aether_channel_send(reply, &response);
        (void)aether_destroy_handle(reply);
        if (connection != NULL)
            *connection = (struct connection){0};
        return;
    }
    answer(connection, AETHER_OK, NULL);
}

/* Whether this connection may put pixels on the screen. */
/* Whether this connection may take the screen. */
static bool may_take_screen(const struct connection *connection) {
    return display.master == 0 || connection->master ||
           display.master == connection_number(connection);
}

/* Whether this connection's frames are the ones on the screen. */
static bool may_present(const struct connection *connection) {
    return display.master == connection_number(connection);
}

static void serve(struct connection *connection,
                  const struct aether_message *message) {
    struct aether_display_control control;
    if (message->control_length != sizeof(control)) {
        connection->operation = AETHER_DISPLAY_CLOSE;
        answer(connection, AETHER_INVALID, NULL);
        return;
    }
    memcpy(&control, message->control, sizeof(control));
    if (control.version != AETHER_DISPLAY_VERSION ||
        control.operation <= AETHER_DISPLAY_CONNECT ||
        control.operation > AETHER_DISPLAY_OPERATION_MAX) {
        connection->operation = AETHER_DISPLAY_CLOSE;
        answer(connection, AETHER_NOT_SUPPORTED, NULL);
        return;
    }
    connection->operation = control.operation;
    uint64_t out[AETHER_DISPLAY_SLOTS] = {0};
    switch (control.operation) {
    case AETHER_DISPLAY_INFO:
        /* Asked of the device rather than answered from the last answer it
         * gave. */
        (void)query_display();
        out[0] = display.device.info.outputs;
        out[1] = display.width;
        out[2] = display.height;
        out[3] = AETHER_DISPLAY_FORMAT_XRGB8888;
        answer(connection, AETHER_OK, out);
        return;
    case AETHER_DISPLAY_CREATE: {
        /* The bring-up frame has no client to release it. Give it back before
         * allocating fbcon's frame, including its peak allocation at boot. */
        if (boot_buffer != NULL) {
            destroy_buffer(boot_buffer);
            boot_buffer = NULL;
        }
        struct buffer *buffer = allocate_buffer();
        if (buffer == NULL) {
            answer(connection, AETHER_NO_MEMORY, NULL);
            return;
        }
        int result = create_buffer(
            (uint32_t)control.arguments[0], (uint32_t)control.arguments[1],
            (uint32_t)control.arguments[2], control.arguments[3], buffer);
        if (result != AETHER_OK) {
            ufree(buffer);
            answer(connection, result, NULL);
            return;
        }
        result = retain_buffer(connection, buffer);
        if (result != AETHER_OK) {
            destroy_buffer(buffer);
            answer(connection, result, NULL);
            return;
        }
        out[0] = buffer->resource;
        out[1] = buffer->stride;
        out[2] = buffer->size;
        /* The pixels travel as a capability: the client maps the very memory
         * the device reads from and draws into it, so nothing is copied on the
         * way to the screen. */
        connection->response.capability = buffer->memory;
        connection->response.offset = 0;
        connection->response.length = (uint64_t)buffer->size;
        /* `INSPECT` travels with the rest because a buffer is the one piece of
         * memory in this system that is meant to leave the program that made
         * it: a client renders into one and hands it to a compositor as a
         * descriptor, and the compositor has to be able to say *which* buffer
         * the memory it just received is. */
        connection->response.rights =
            AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE |
            AETHER_RIGHT_TRANSFER | AETHER_RIGHT_INSPECT |
            AETHER_RIGHT_DUPLICATE;
        answer(connection, AETHER_OK, out);
        return;
    }
    case AETHER_DISPLAY_RESOURCE: {
        /* A machine with no renderer has no resources, and says so in the same
         * words it says it in for the capset: refused, rather than answered
         * with a name that would fail at the first draw. */
        if (!display.renderer.present) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        /* The parameters are the struct written into the slots, which is how
         * eleven numbers travel in six: see `struct aether_display_resource`,
         * whose static assertion is what keeps the two the same size. */
        struct aether_display_resource settings;
        memcpy(&settings, control.arguments, sizeof(settings));
        struct buffer_reference *reference =
            uhashmap_get(&connection->buffers, settings.buffer);
        struct buffer *buffer = reference != NULL ? reference->buffer : NULL;
        if (buffer == NULL) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        int result = create_resource_3d(connection, buffer,
                                        ensure_context(connection), &settings);
        if (result != AETHER_OK) {
            answer(connection, result, NULL);
        }
        return;
    }
    case AETHER_DISPLAY_TRANSFER: {
        /* The renderer half of the same guard the resource needed: there is no
         * resource to move pixels through on a machine that cannot render. */
        if (!display.renderer.present) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        struct aether_display_transfer settings;
        memcpy(&settings, control.arguments, sizeof(settings));
        struct buffer *buffer = find_buffer(settings.buffer);
        if (buffer == NULL) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        int result = transfer_box(connection, buffer, &settings);
        if (result != AETHER_OK)
            answer(connection, result, NULL);
        return;
    }
    case AETHER_DISPLAY_SUBMIT: {
        /* The renderer half again: a machine with no renderer has no context to
         * submit into, and a stream is the one request that is meaningless
         * without one. */
        if (!display.renderer.present) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        /* The struct written into the slots, the way a resource and a transfer
         * are: four numbers do not need the trick, but the shape of the request
         * is the operation's and the static assertion beside the struct is what
         * keeps it from outgrowing the room it travels in. */
        struct aether_display_submit settings;
        memcpy(&settings, control.arguments, sizeof(settings));
        struct buffer *buffer = find_buffer(settings.buffer);
        if (buffer == NULL) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        int result = submit_stream(connection, buffer,
                                   ensure_context(connection), &settings);
        if (result != AETHER_OK)
            answer(connection, result, NULL);
        return;
    }
    case AETHER_DISPLAY_HOLD:
    case AETHER_DISPLAY_IMPORT: {
        bool importing = control.operation == AETHER_DISPLAY_IMPORT;
        aether_handle_t memory = message->capability;
        if (memory == 0) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
        /* The first DMA address indexes candidates. Verify the capability. */
        struct aether_dma_info info;
        int found = aether_dma_info(memory, &info);
        if (found != AETHER_OK) {
            answer(connection, found, NULL);
            return;
        }
        struct buffer *buffer = find_buffer_at(info.address);
        if (buffer == NULL || aether_memory_same(memory, buffer->memory) != 1) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        bool needs_context = importing && buffer->resource3d != 0;
        uint32_t context = needs_context ? ensure_context(connection) : 0;
        if (needs_context && context == 0) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        /* The resource is the maker's; what the importer gets is the right to
         * name it, which is what the attach is. */
        /* Attachment belongs to this live connection/context, not to a
         * resource's last context number: context numbers can be reused while
         * an exported file keeps the resource alive. */
        bool attaching =
            needs_context &&
            uhashmap_get(&connection->buffers, buffer->resource) == NULL;
        int retained = retain_buffer(connection, buffer);
        if (retained != AETHER_OK) {
            answer(connection, retained, NULL);
            return;
        }
        connection->pending_buffer = buffer;
        connection->stage = STAGE_RESOURCE;
        int result = attaching
                         ? display_device_context_attach(
                               &display.device, context, buffer->resource3d,
                               resource_imported, connection)
                         : AETHER_OK;
        if (!attaching || result != AETHER_OK)
            resource_imported(connection, result);
        return;
    }
    case AETHER_DISPLAY_DESTROY: {
        struct buffer_reference *reference =
            uhashmap_get(&connection->buffers, (uint32_t)control.arguments[0]);
        if (reference == NULL) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        release_buffer(connection, reference);
        answer(connection, AETHER_OK, NULL);
        return;
    }
    case AETHER_DISPLAY_SCANOUT: {
        if (control.arguments[0] > UINT32_MAX ||
            (control.arguments[0] == 0 &&
             (control.arguments[1] != 0 || control.arguments[2] != 0))) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
        struct buffer *buffer = find_buffer((uint32_t)control.arguments[0]);
        if (buffer == NULL && control.arguments[0] != 0) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        if (!may_take_screen(connection)) {
            answer(connection, AETHER_DENIED, NULL);
            return;
        }
        /* Taking the screen is the same act as pointing it at something: a
         * client that sets a scanout is the one whose frames are the ones on
         * it. */
        if (buffer == NULL) {
            /* Nothing to show, which needs no transfer and no second command:
             * one round trip to the device and the screen is dark. */
            int result = set_scanout(NULL);
            display.master = connection_number(connection);
            display.scanout = 0;
            answer(connection, result, NULL);
            return;
        }
        /* A buffer is one the device has to read the pixels out of first, so
         * this parks like a present does and is answered when the device has
         * taken both commands. */
        int result = start_scanout(connection, buffer, control.arguments[1],
                                   control.arguments[2]);
        if (result != AETHER_OK)
            answer(connection, result, NULL);
        else
            display.master = connection_number(connection);
        return;
    }
    case AETHER_DISPLAY_PRESENT: {
        struct buffer *buffer = find_buffer((uint32_t)control.arguments[0]);
        if (buffer == NULL) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        if (!may_present(connection)) {
            answer(connection, AETHER_DENIED, NULL);
            return;
        }
        uint32_t x = (uint32_t)control.arguments[1];
        uint32_t y = (uint32_t)control.arguments[2];
        uint32_t width = (uint32_t)control.arguments[3];
        uint32_t height = (uint32_t)control.arguments[4];
        if (width == 0 || height == 0 || x >= buffer->width ||
            y >= buffer->height || width > buffer->width - x ||
            height > buffer->height - y) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
        int result = start_present(connection, buffer, x, y, width, height);
        if (result != AETHER_OK)
            answer(connection, result, NULL);
        /* A present that has been handed to the device is answered by the
         * device, not here: the connection keeps its stage and the main loop
         * carries on. */
        return;
    }
    case AETHER_DISPLAY_CAPSET: {
        /* The machine's renderer, described. */
        if (!display.renderer.present) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        size_t size = round_to_page(display.renderer.bytes);
        int64_t memory = display_device_memory(&display.device, size, true);
        if (memory < 0) {
            answer(connection, (int)memory, NULL);
            return;
        }
        aether_handle_t handle = (aether_handle_t)memory;
        int64_t address = aether_map_any(0, handle, 0, size,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            (void)aether_destroy_handle(handle);
            answer(connection, (int)address, NULL);
            return;
        }
        size_t written = 0;
        int result = display_device_capset(
            &display.device, (void *)(uintptr_t)address, size, &written);
        if (result == AETHER_OK && written != display.renderer.bytes)
            result = AETHER_FAULT;
        (void)aether_unmap(0, (uint64_t)address, size);
        if (result != AETHER_OK) {
            (void)aether_destroy_handle(handle);
            answer(connection, result, NULL);
            return;
        }
        out[0] = display.renderer.version;
        out[1] = display.renderer.bytes;
        out[2] = size;
        connection->response.capability = handle;
        connection->response.offset = 0;
        connection->response.length = (uint64_t)size;
        connection->response.rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ;
        answer(connection, AETHER_OK, out);
        return;
    }
    case AETHER_DISPLAY_PARAMETER: {
        /* What the machine is, one question at a time. */
        switch (control.arguments[0]) {
        case AETHER_DISPLAY_PARAM_3D_FEATURES:
            out[0] = display.renderer.present ? 1U : 0U;
            break;
        case AETHER_DISPLAY_PARAM_CAPSET_QUERY_FIX:
            /* True of this server by construction rather than by the device's
             * good behaviour: the description is fetched by asking, its length
             * is counted against the length the device promised, and one that
             * came up short is refused rather than passed on. */
            out[0] = 1U;
            break;
        case AETHER_DISPLAY_PARAM_RESOURCE_BLOB:
        case AETHER_DISPLAY_PARAM_HOST_VISIBLE:
        case AETHER_DISPLAY_PARAM_CROSS_DEVICE:
            /* The three that are not implemented, and zero is the whole of what
             * a client needs: each says how a resource may be made, and the way
             * it is made here is the one that was always there. */
            out[0] = 0U;
            break;
        case AETHER_DISPLAY_PARAM_CONTEXT_INIT:
            /* Whether a client may have a context of its own -- and the answer
             * is the context, made here, on the ask. */
            out[0] = ensure_context(connection) != 0 ? 1U : 0U;
            break;
        case AETHER_DISPLAY_PARAM_SUPPORTED_CAPSET_IDS:
            /* A bit per identifier, which is the shape the uapi's own mask
             * takes: bit `id` is set for each renderer the machine would
             * accept. */
            out[0] = display.renderer.present && display.renderer.id < 32U
                         ? UINT64_C(1) << display.renderer.id
                         : 0U;
            break;
        default:
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        answer(connection, AETHER_OK, out);
        return;
    }
    case AETHER_DISPLAY_IDENTITY: {
        /* What the device is, in a description of its own. */
        /* The answer is the identity and the memory it landed in, and the two
         * have to agree: memory is a whole number of pages, and the description
         * is the structure. */
        size_t size = round_to_page(sizeof(struct aether_display_identity));
        int64_t memory =
            aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0) {
            answer(connection, (int)memory, NULL);
            return;
        }
        aether_handle_t handle = (aether_handle_t)memory;
        int64_t address = aether_map_any(0, handle, 0, size,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            (void)aether_destroy_handle(handle);
            answer(connection, (int)address, NULL);
            return;
        }
        build_identity((struct aether_display_identity *)(uintptr_t)address);
        (void)aether_unmap(0, (uint64_t)address, size);
        out[0] = size;
        connection->response.capability = handle;
        connection->response.offset = 0;
        connection->response.length = (uint64_t)size;
        connection->response.rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ;
        answer(connection, AETHER_OK, out);
        return;
    }
    case AETHER_DISPLAY_BOOT_ACCESS:
        if (control.arguments[0] > 1) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
        answer(connection,
               set_boot_access(connection, control.arguments[0] != 0), NULL);
        return;
    case AETHER_DISPLAY_RETIRE:
        if (!display.device.info.boot_framebuffer || connection->master) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        display.retiring = true;
        answer(connection, AETHER_OK, NULL);
        return;
    case AETHER_DISPLAY_CLOSE:
        connection->closing = true;
        answer(connection, AETHER_OK, NULL);
        return;
    default:
        answer(connection, AETHER_NOT_SUPPORTED, NULL);
        return;
    }
}

static void poll_endpoint(void) {
    struct aether_completion completion;
    aether_handle_t capability;
    if (aether_queue_receive(display.queue, (void *)display.mapping,
                             &completion, &capability) != AETHER_OK)
        return;
    struct ambus_control bus;
    if (capability == 0 && ambus_decode(&completion, &bus) == AETHER_OK) {
        if (!display.registered && bus.operation == AMBUS_REGISTER &&
            completion.cookie == 1) {
            if (bus.status != AETHER_OK) {
                static const char message[] =
                    "display: registration with the bus failed\n";
                log_text(AETHER_LOG_ERROR, message, sizeof(message) - 1);
            }
#ifndef AETHER_SIMPLE_DISPLAY
            if (bus.status == AETHER_OK) {
                int result =
                    virtio_gpu_cdev_start(display.endpoint, display.channel, 0);
                if (result != AETHER_OK)
                    log_failure("registering DRM character devices", result);
            }
#endif
            display.registered = true;
        }
        return;
    }
    if (completion.flags != AETHER_COMPLETION_CHANNEL) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return;
    }
    struct aether_display_control control;
    if (aether_display_decode(&completion, &control) != AETHER_OK ||
        control.operation != AETHER_DISPLAY_CONNECT) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return;
    }
    create_connection(capability, control.flags, completion.cookie,
                      control.arguments[0]);
}

static bool flush_response(struct connection *connection) {
    if (connection->responding) {
        int result =
            aether_channel_send(connection->reply, &connection->response);
        if (result == AETHER_BUSY &&
            aether_clock(AETHER_CLOCK_MONOTONIC) < connection->deadline)
            return false;
        if (result != AETHER_OK || connection->closing) {
            close_connection(connection);
            return false;
        }
        connection->responding = false;
        connection->response = (struct aether_message){0};
        connection->deadline =
            aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT_NS;
    }
    return connection->active;
}

static void poll_connection(struct connection *connection) {
    if (connection->stage != STAGE_IDLE || !flush_response(connection))
        return;
    struct aether_completion completion;
    aether_handle_t memory;
    int result = aether_queue_receive(
        connection->queue, (void *)connection->mapping, &completion, &memory);
    if (result != AETHER_OK) {
        if (result != AETHER_BUSY ||
            aether_channel_status(connection->reply) != AETHER_OK)
            close_connection(connection);
        return;
    }
    /* A request may carry a memory object, and one does: `IMPORT` is the
     * operation whose subject is a capability rather than a number, because
     * what a program holding another's buffer has is a handle to the memory and
     * not a name this service minted. */
    connection->response.cookie = completion.cookie;
    struct aether_message message = {
        .capability = memory, .control_length = completion.control_length};
    memcpy(message.control, completion.control, sizeof(message.control));
    serve(connection, &message);
    if (message.capability != 0)
        (void)aether_destroy_handle(message.capability);
}

static int build_wait_set(struct aether_queue_wait *waits) {
    size_t count = 0;
    waits[count++] =
        (struct aether_queue_wait){display.queue, AETHER_QUEUE_WAIT_NEXT};
    for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
        const struct connection *connection = &display.connections[index];
        if (!connection->active || connection->mapping == 0 ||
            connection->stage != STAGE_IDLE || connection->responding)
            continue;
        waits[count++] = (struct aether_queue_wait){connection->queue,
                                                    AETHER_QUEUE_WAIT_NEXT};
    }
    return (int)count;
}

static int publish(const struct aether_bootstrap *bootstrap) {
    display.endpoint = bootstrap->endpoint;
    int64_t handle = aether_queue_create(32);
    if (handle < 0)
        return (int)handle;
    display.queue = (uint64_t)handle;
    int64_t address = aether_queue_map(display.queue, 0, 0);
    if (address < 0)
        return (int)address;
    display.mapping = (uintptr_t)address;
    handle = aether_channel_create(display.queue);
    if (handle < 0)
        return (int)handle;
    display.channel = (uint64_t)handle;
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
    int result;
    do {
        result = ambus_register(bootstrap->endpoint, display.channel,
                                display.device.info.boot_framebuffer
                                    ? "display/simple"
                                    : "display/0",
                                1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    return result;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    struct aether_kernel_info memory_info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &memory_info,
                               sizeof(memory_info)) == sizeof(memory_info)) {
        uint64_t bytes = memory_info.total_pages * memory_info.page_size;
        if (bytes < UINT64_C(64) * 1024 * 1024)
            frame_budget = bytes / 16;
    }
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->devices == 0 ||
        bootstrap->endpoint == 0) {
        /* Nothing here can be recovered from and nothing after it would mean
         * anything, so it is worth saying rather than only returning: a driver
         * started without its device was started by a boot configuration that
         * has to change, and the number alone does not say that. */
        static const char bare[] = "display: started without a device\n";
        log_text(AETHER_LOG_ERROR, bare, sizeof(bare) - 1);
        return AETHER_INVALID;
    }
    /* A machine without this driver's device is one it has nothing to do on;
     * other GPUs have drivers of their own. */
    int result = bring_up(bootstrap);
    if (result == AETHER_NOT_FOUND) {
#ifdef AETHER_SIMPLE_DISPLAY
        static const char absent[] = "simple: no boot framebuffer\n";
#else
        static const char absent[] = "display: no virtio-gpu device\n";
#endif
        log_text(AETHER_LOG_INFO, absent, sizeof(absent) - 1);
        return AETHER_OK;
    }
    if (result != AETHER_OK) {
        log_failure("bringing up the device", result);
        return result;
    }
    result = query_display();
    if (result == AETHER_NOT_FOUND) {
        static const char dark[] = "display: no scanout is enabled\n";
        log_text(AETHER_LOG_INFO, dark, sizeof(dark) - 1);
        return AETHER_OK;
    }
    if (result != AETHER_OK) {
        log_failure("reading the scanout", result);
        return result;
    }
    /* Every way this can stop is named where it stops, so there is nothing left
     * for a reader to learn from a second line saying only that it was the
     * first frame that did not happen. */
    result = self_check();
    if (result != AETHER_OK)
        return result;
    result = publish(bootstrap);
    if (result != AETHER_OK) {
        log_failure("publishing the service", result);
        return result;
    }
    static const char ready[] = "display: ready\n";
    log_text(AETHER_LOG_INFO, ready, sizeof(ready) - 1);

    struct aether_queue_wait waits[CONNECTION_LIMIT + 1U];
    for (;;) {
        for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
            if (display.connections[index].active)
                poll_connection(&display.connections[index]);
        }
        poll_endpoint();
        if (display_device_pending(&display.device))
            (void)display_device_poll(&display.device);
        /* Send completions in this pass; retry backpressure with a deadline. */
        bool parked = false;
        bool owed = false;
        for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
            struct connection *connection = &display.connections[index];
            if (!connection->active)
                continue;
            if (connection->responding)
                (void)flush_response(connection);
            if (!connection->active)
                continue;
            parked |= connection->stage != STAGE_IDLE;
            owed |= connection->responding;
        }
        collect_buffers();
        if (display.retiring && !parked && !owed) {
            for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index)
                if (display.connections[index].active)
                    close_connection(&display.connections[index]);
            if (boot_buffer != NULL) {
                destroy_buffer(boot_buffer);
                boot_buffer = NULL;
            }
            collect_buffers();
            display_device_stop(&display.device);
            static const char released[] =
                "simple: boot framebuffer released\n";
            log_text(AETHER_LOG_INFO, released, sizeof(released) - 1);
            return AETHER_OK;
        }
        int count = build_wait_set(waits);
        uint64_t deadline =
            parked || owed ? (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) +
                                        COMMAND_POLL_NS)
                           : AETHER_WAIT_FOREVER;
        (void)aether_wait_queues(waits, (size_t)count, deadline);
    }
}
