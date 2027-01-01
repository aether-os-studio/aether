/* The graphics service. */

#ifndef AETHER_SIMPLE_DISPLAY
#include "../virtio-gpu/cdev.h"
#endif
#include <aether/ddi.h>
#include "device.h"
#include <aether/hashmap.h>
#include <aether/ring.h>
#include <aether/umalloc.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/cpu.h>
#include <aether/display.h>
#include <aether/libdevice.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/wait-set.h>
#include <stdatomic.h>

#define TEXT_LIMIT 256U
#define RESOURCE_FIRST 1U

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
    bool creating, host, retired;
    bool used;
    uint32_t resource;
    /* The 3D resource made over this buffer's memory, and the extent it was
     * made with -- what a transfer may name. */
    uint32_t resource3d;
    struct connection *producer;
    uint64_t last_write;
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

/* Consecutive, compatible ranges accumulate while the device owns the
 * previous range. No command parsing or copying is needed. */
struct command_stream {
    struct device_port port;
    struct aether_display_submit pending, next;
    aether_handle_t memory;
    uint64_t queued, submitted, completed;
    struct aether_display_progress *progress;
    aether_handle_t progress_memory;
    int error;
};

struct connection {
    struct connection *next;
    struct command_stream stream;
    struct aether_message request;
    uint64_t read_barrier;
    bool waiting;
    struct uhashmap buffers;
    struct buffer_reference *references;
    uint32_t role, renderer;
    bool closing;
    bool boot_suspended;
    /* The device context this connection's renderer objects live in, or zero
     * when it has not asked for one. */
    struct program_context *program;
    /* Which program this connection belongs to, in the caller's own words --
     * the identifier the kernel gives a program, sent with the connection. */
    uint64_t identity;
    struct device_port requests;
    aether_handle_t reply;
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
    struct program_context *next;
    uint64_t identity;
    uint32_t context, renderer;
    size_t connections;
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
    struct connection *master;
    /* The resource the device is scanning out, so that giving a buffer back can
     * take the screen off it first. */
    uint32_t scanout, scanout_width, scanout_height;
    struct buffer *buffers;
    struct uhashmap identifiers;
    struct uhashmap addresses;
    struct connection *connections;
    struct program_context *programs;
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

static const struct display_renderer *renderer(uint32_t id) {
    const struct display_device_info *info = &display.device.info;
    for (size_t i = 0; i < info->renderer_count; ++i)
        if (!id || id == info->renderers[i].id)
            return &info->renderers[i];
    return NULL;
}

static uint32_t ensure_context(struct connection *connection) {
    if (connection->program != NULL)
        return connection->program->context;
    struct program_context **slot = &display.programs;
    const struct display_renderer *selected = renderer(connection->renderer);
    if (!selected)
        return 0;
    uint32_t number = 1;
    for (struct program_context *program = display.programs; program != NULL;
         program = program->next) {
        if (connection->role != AETHER_DISPLAY_RENDER &&
            program->renderer == selected->id && connection->identity != 0 &&
            program->identity == connection->identity) {
            ++program->connections;
            connection->program = program;
            return program->context;
        }
        if (program->context == number) {
            slot = &program->next;
            ++number;
        }
    }
    if (number == 0)
        return 0;
    struct program_context *program = umalloc(sizeof(*program));
    if (program == NULL ||
        display_device_context_create(&display.device, number, selected->id)) {
        ufree(program);
        return 0;
    }
    *program = (struct program_context){
        .next = *slot,
        .identity = connection->role == AETHER_DISPLAY_RENDER
                        ? 0
                        : connection->identity,
        .renderer = selected->id,
        .context = number,
        .connections = 1};
    *slot = connection->program = program;
    return number;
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
    if (--buffer->references != 0 || buffer->retired)
        return;
    /* A capability can still be in transit to an importer when the
     * producing context releases its last reference. */
    buffer->retired = true;
    buffer->retired_next = retired_buffers;
    retired_buffers = buffer;
}

static void release_buffer(struct connection *connection,
                           struct buffer_reference *reference) {
    struct buffer *buffer = reference->buffer;
    if (buffer->producer == connection)
        buffer->producer = NULL;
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
    struct program_context *program = connection->program;
    while (connection->references != NULL)
        release_buffer(connection, connection->references);
    uhashmap_destroy(&connection->buffers);
    if (program == NULL || --program->connections != 0)
        return;
    struct program_context **link = &display.programs;
    while (*link != program)
        link = &(*link)->next;
    *link = program->next;
    (void)display_device_context_destroy(&display.device, program->context);
    ufree(program);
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
    struct buffer *buffer = uhashmap_get(&display.identifiers, identifier);
    return buffer && buffer->references ? buffer : NULL;
}

static bool buffer_exported(const struct buffer *buffer) {
    return (buffer->host || buffer->resource3d) && buffer->memory &&
           aether_memory_busy(buffer->memory) == 1;
}

/* The buffer a piece of the device's memory is, which is the lookup an import
 * needs and no other operation does. */
static struct buffer *find_buffer_at(uint64_t address) {
    struct buffer *buffer = uhashmap_get(&display.addresses, address);
    return buffer && (buffer->references || buffer_exported(buffer)) ? buffer
                                                                     : NULL;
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
        if (uhashmap_get(&connection->buffers, buffer->resource))
            buffer->producer = connection;
        buffer->width3d = connection->pending_settings.width;
        buffer->height3d = connection->pending_settings.height;
        buffer->depth3d = connection->pending_settings.depth;
        if (buffer->depth3d < connection->pending_settings.array_size)
            buffer->depth3d = connection->pending_settings.array_size;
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
    if (buffer->host || buffer->memory == 0 || buffer->size == 0 ||
        settings->width == 0 || settings->height == 0)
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
    if (buffer->producer && buffer->producer->stream.error)
        return buffer->producer->stream.error;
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

static bool stream_busy(const struct command_stream *stream) {
    return stream->completed != stream->submitted ||
           (!stream->error && (stream->pending.length || stream->next.length ||
                               (stream->port.mapping &&
                                aether_queue_pending(stream->port.mapping))));
}

static void publish_progress(struct command_stream *stream) {
    if (!stream->progress)
        return;
    atomic_store_explicit(&stream->progress->error, stream->error,
                          memory_order_release);
    atomic_store_explicit(&stream->progress->completed, stream->completed,
                          memory_order_release);
    aether_ring_notify(&stream->progress->changed);
}

static void stream_done(void *opaque, int result) {
    struct command_stream *stream = opaque;
    stream->completed = stream->submitted;
    if (result != AETHER_OK) {
        stream->error = result;
        stream->submitted = stream->completed = stream->queued;
        stream->pending.length = 0;
    }
    publish_progress(stream);
}

static void dispatch_stream(struct connection *connection) {
    struct command_stream *stream = &connection->stream;
    if (!stream->pending.length || stream->completed != stream->submitted)
        return;
    stream->submitted = stream->queued;
    int result = display_device_submit(
        &display.device, connection->program->context, stream->memory,
        &stream->pending, stream_done, stream);
    if (result == AETHER_BUSY) {
        stream->submitted = stream->completed;
        return;
    }
    stream->pending.length = 0;
    if (result != AETHER_OK)
        stream_done(stream, result);
}

static bool contiguous(const struct command_stream *stream,
                       const struct aether_display_submit *next) {
    const struct aether_display_submit *pending = &stream->pending;
    return !pending->length ||
           (!(pending->flags & AETHER_DISPLAY_SUBMIT_FENCE) &&
            pending->buffer == next->buffer &&
            pending->timeline == next->timeline &&
            (uint64_t)pending->offset + pending->length == next->offset &&
            next->length <=
                display.device.info.max_stream_bytes - pending->length);
}

static int append_stream(struct connection *connection,
                         const struct buffer *buffer,
                         const struct aether_display_submit *settings) {
    struct command_stream *stream = &connection->stream;
    if (stream->error)
        return stream->error;
    struct buffer_reference *ref =
        uhashmap_get(&connection->buffers, settings->output);
    if (settings->output && (!ref || ref->buffer->producer != connection))
        return AETHER_NOT_FOUND;
    if (!settings->output && !(settings->flags & AETHER_DISPLAY_SUBMIT_FENCE))
        return AETHER_INVALID;
    if (stream->queued == UINT64_MAX)
        return AETHER_LIMIT;
    if (stream->pending.length) {
        stream->pending.length += settings->length;
    } else {
        stream->memory = buffer->memory;
        stream->pending = *settings;
    }
    stream->pending.flags = settings->flags & AETHER_DISPLAY_SUBMIT_FENCE;
    ++stream->queued;
    if (settings->output)
        ref->buffer->last_write = stream->queued;
    return AETHER_OK;
}

/* The device reads the client's stream directly through a descriptor chain. */
static int submit_stream(struct connection *connection,
                         const struct buffer *buffer, uint32_t context,
                         const struct aether_display_submit *settings) {
    if (buffer->host || !uhashmap_get(&connection->buffers, buffer->resource))
        return AETHER_NOT_FOUND;
    if (context == 0)
        return AETHER_NOT_SUPPORTED;
    if ((settings->flags &
         ~(AETHER_DISPLAY_SUBMIT_FENCE | AETHER_DISPLAY_SUBMIT_APPEND)) ||
        (!settings->length &&
         !(settings->flags & AETHER_DISPLAY_SUBMIT_FENCE)) ||
        (settings->length & 3U) != 0 || (settings->offset & 3U) != 0)
        return AETHER_INVALID;
    if (settings->offset > buffer->size ||
        settings->length > buffer->size - settings->offset)
        return AETHER_INVALID;
    if (settings->length > display.device.info.max_stream_bytes)
        return AETHER_LIMIT;
    if (settings->flags & AETHER_DISPLAY_SUBMIT_APPEND)
        return append_stream(connection, buffer, settings);
    if (connection->stream.error)
        return connection->stream.error;
    connection->stage = STAGE_RENDER;
    int result = display_device_submit(&display.device, context, buffer->memory,
                                       settings, render_done, connection);
    if (result != AETHER_OK)
        connection->stage = STAGE_IDLE;
    return result;
}

/* The two rings share a producer and an ordered cookie sequence. Snapshot
 * the producer position before sampling a different connection's image. */
static uint64_t published(const struct command_stream *stream) {
    const struct aether_queue_header *header = stream->port.mapping;
    if (!header)
        return stream->queued;
    uint64_t tail = atomic_load_explicit(&header->tail, memory_order_acquire);
    const struct aether_queue_control *control =
        aether_queue_control_view(header);
    if (control && header->fast_capacity)
        tail += atomic_load_explicit(&control->fast_tail, memory_order_acquire);
    return tail;
}

static int receive_range(struct command_stream *stream) {
    struct aether_completion entry;
    aether_handle_t memory = 0;
    uint64_t sequence = stream->queued + 1;
    int result =
        aether_queue_receive_ordered(stream->port.queue, stream->port.mapping,
                                     sequence, UINT64_MAX, &entry, &memory);
    if (result)
        return result;
    if (memory)
        (void)aether_destroy_handle(memory);
    if (entry.cookie != sequence || memory || entry.flags ||
        entry.control_length != sizeof(stream->next))
        return AETHER_INVALID;
    memcpy(&stream->next, entry.control, sizeof(stream->next));
    if ((stream->next.flags & ~AETHER_DISPLAY_SUBMIT_FENCE) !=
            AETHER_DISPLAY_SUBMIT_APPEND ||
        !stream->next.length)
        return AETHER_INVALID;
    return AETHER_OK;
}

static void collect_stream(struct connection *connection) {
    struct command_stream *stream = &connection->stream;
    if (!stream->port.mapping || stream->error)
        return;
    /* Service only the snapshot so a busy client cannot monopolize the GPU. */
    uint64_t end = published(stream);
    while (stream->queued < end) {
        if (!stream->next.length) {
            int result = receive_range(stream);
            if (result == AETHER_BUSY)
                return;
            if (result) {
                stream->error = result;
                break;
            }
        }
        if (!contiguous(stream, &stream->next))
            return;
        struct buffer_reference *ref =
            uhashmap_get(&connection->buffers, stream->next.buffer);
        int result =
            ref ? submit_stream(connection, ref->buffer,
                                connection->program->context, &stream->next)
                : AETHER_NOT_FOUND;
        if (result) {
            stream->error = result;
            break;
        }
        stream->next.length = 0;
    }
    if (stream->error) {
        stream->pending.length = 0;
        publish_progress(stream);
    }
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
    if (buffer->memory)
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
    struct buffer **link = &retired_buffers;
    while (*link) {
        struct buffer *buffer = *link;
        if (!buffer->references && buffer_exported(buffer)) {
            link = &buffer->retired_next;
            continue;
        }
        *link = buffer->retired_next;
        buffer->retired = false;
        if (!buffer->references)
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
        display.scanout_width = rect.width;
        display.scanout_height = rect.height;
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
    for (uint64_t ordinal = 0;; ++ordinal) {
        struct aether_device_info info;
        int probe = ddi_resource_at(ordinal, &info);
        if (probe)
            return probe;
        int result =
            display_device_open(&display.device, bootstrap->ddi, &info);
        if (result == AETHER_NOT_FOUND)
            continue;
        if (result != AETHER_OK)
            return result;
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
    display.scanout_width = buffer->width;
    display.scanout_height = buffer->height;
    boot_buffer = buffer;
    return AETHER_OK;
}

static void build_identity(struct aether_display_identity *identity) {
    *identity = display.device.info.identity;
}

/* --- Serving -------------------------------------------------------------- */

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
    if (!display.device.info.boot_framebuffer ||
        connection->role != AETHER_DISPLAY_CONSOLE)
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
    if (display.master == connection)
        display.master = NULL;
    /* The connection gives up its claim on its program's context, and the
     * context itself goes with the last claim -- taking everything made in it,
     * with one command to the device rather than an enumeration of a renderer's
     * objects. */
    release_context(connection);
    if (connection->response.capability &&
        (connection->operation == AETHER_DISPLAY_IDENTITY ||
         connection->operation == AETHER_DISPLAY_CAPTURE))
        aether_destroy_handle(connection->response.capability);
    if (connection->stream.progress) {
        connection->stream.error = AETHER_CLOSED;
        publish_progress(&connection->stream);
        aether_unmap(0, (uintptr_t)connection->stream.progress,
                     AETHER_PAGE_SIZE);
        aether_destroy_handle(connection->stream.progress_memory);
    }
    device_port_close(&connection->stream.port);
    device_port_close(&connection->requests);
    if (connection->reply != 0)
        (void)aether_destroy_handle(connection->reply);
    ufree(connection);
}

static void describe_screen(struct connection *connection) {
    const uint64_t args[AETHER_DISPLAY_SLOTS] = {
        display.device.info.outputs,
        display.width,
        display.height,
        AETHER_DISPLAY_FORMAT_XRGB8888,
        display.device.info.max_stream_bytes,
        AETHER_DISPLAY_STAGED_SCANOUT | (display.device.info.boot_framebuffer
                                             ? AETHER_DISPLAY_BOOT_FRAMEBUFFER
                                             : 0U)};
    answer(connection, AETHER_OK, args);
}

static void create_connection(aether_handle_t reply, uint32_t role,
                              uint64_t cookie, uint64_t identity) {
    int result = AETHER_OK;
    struct connection *connection = umalloc(sizeof(*connection));
    if (connection == NULL) {
        result = AETHER_NO_MEMORY;
    } else {
        *connection = (struct connection){.next = display.connections,
                                          .reply = reply,
                                          .role = role,
                                          .identity = identity,
                                          .operation = AETHER_DISPLAY_CONNECT,
                                          .response = {.cookie = cookie}};
        result = device_port_open(&connection->requests);
        if (result == AETHER_OK) {
            connection->response.capability = connection->requests.channel;
            connection->response.rights = AMBUS_CHANNEL_RIGHTS;
        }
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
        if (connection != NULL)
            close_connection(connection);
        else
            (void)aether_destroy_handle(reply);
        return;
    }
    display.connections = connection;
    describe_screen(connection);
}

/* Whether this connection may take the screen. */
static bool may_take_screen(const struct connection *connection) {
    return connection->role == AETHER_DISPLAY_MASTER ||
           (connection->role == AETHER_DISPLAY_CONSOLE &&
            (!display.master || display.master == connection));
}

/* Whether this connection's frames are the ones on the screen. */
static bool may_present(const struct connection *connection) {
    return display.master == connection;
}

static int capture(struct connection *connection, uint64_t *out) {
    struct buffer *buffer = display.buffers;
    while (buffer && scanout_resource(buffer) != display.scanout)
        buffer = buffer->next;
    if (!buffer)
        return AETHER_NOT_FOUND;
    if (!buffer->memory || buffer->resource3d)
        return AETHER_NOT_SUPPORTED;
    uint32_t width = display.scanout_width, height = display.scanout_height;
    if (!width || width > buffer->width || !height || height > buffer->height)
        return AETHER_INVALID;
    size_t size = (size_t)buffer->stride * height;
    if (size > buffer->size)
        return AETHER_INVALID;
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    size_t mapped = round_to_page(size);
    int64_t source =
        aether_map_any(0, buffer->memory, 0, mapped, AETHER_PROT_READ);
    int status = (int)source;
    if (source >= 0) {
        status = aether_memory_write((aether_handle_t)memory, 0,
                                     (const void *)(uintptr_t)source, size);
        (void)aether_unmap(0, (uintptr_t)source, mapped);
    }
    if (!status)
        status = aether_memory_seal((aether_handle_t)memory);
    if (status) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return status;
    }
    connection->response.capability = (aether_handle_t)memory;
    connection->response.length = size;
    connection->response.rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ;
    out[0] = width;
    out[1] = height;
    out[2] = buffer->stride;
    out[3] = buffer->format;
    return AETHER_OK;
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
    case AETHER_DISPLAY_CAPTURE: {
        int status = capture(connection, out);
        answer(connection, status, status ? NULL : out);
        return;
    }
    case AETHER_DISPLAY_INFO:
        /* Asked of the device rather than answered from the last answer it
         * gave. */
        (void)query_display();
        describe_screen(connection);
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
        if (!display.device.info.renderer_count) {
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
        if (!display.device.info.renderer_count) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        struct aether_display_transfer settings;
        memcpy(&settings, control.arguments, sizeof(settings));
        struct buffer_reference *ref =
            uhashmap_get(&connection->buffers, settings.buffer);
        struct buffer *buffer = ref ? ref->buffer : NULL;
        if (buffer == NULL) {
            answer(connection, AETHER_NOT_FOUND, NULL);
            return;
        }
        int result = transfer_box(connection, buffer, &settings);
        if (result != AETHER_OK)
            answer(connection, result, NULL);
        return;
    }
    case AETHER_DISPLAY_STREAM: {
        if (!display.device.info.renderer_count ||
            !ensure_context(connection)) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        struct device_port *port = &connection->stream.port;
        if (control.arguments[0] == AETHER_DISPLAY_STREAM_PROGRESS) {
            struct command_stream *stream = &connection->stream;
            if (!port->queue || stream->progress) {
                answer(connection, AETHER_INVALID, NULL);
                return;
            }
            int64_t memory = aether_memory_create_shared(
                AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (memory < 0) {
                answer(connection, (int)memory, NULL);
                return;
            }
            int64_t address =
                aether_map_any(0, (aether_handle_t)memory, 0, AETHER_PAGE_SIZE,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (address < 0) {
                aether_destroy_handle((aether_handle_t)memory);
                answer(connection, (int)address, NULL);
                return;
            }
            stream->progress_memory = (aether_handle_t)memory;
            stream->progress = (void *)(uintptr_t)address;
            publish_progress(stream);
            connection->response.capability = stream->progress_memory;
            connection->response.length = AETHER_PAGE_SIZE;
            connection->response.rights =
                AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE;
            answer(connection, AETHER_OK, NULL);
            return;
        }
        int result = port->queue ? AETHER_BUSY : device_port_open(port);
        if (!result) {
            connection->response.capability = port->channel;
            connection->response.rights = AMBUS_CHANNEL_RIGHTS;
        }
        answer(connection, result, NULL);
        return;
    }
    case AETHER_DISPLAY_SUBMIT: {
        /* The renderer half again: a machine with no renderer has no context to
         * submit into, and a stream is the one request that is meaningless
         * without one. */
        if (!display.device.info.renderer_count) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        /* The struct written into the slots, the way a resource and a transfer
         * are: four numbers do not need the trick, but the shape of the request
         * is the operation's and the static assertion beside the struct is what
         * keeps it from outgrowing the room it travels in. */
        struct aether_display_submit settings;
        memcpy(&settings, control.arguments, sizeof(settings));
        if (settings.flags == AETHER_DISPLAY_SUBMIT_DRAIN && !settings.length) {
            answer(connection, connection->stream.error, NULL);
            return;
        }
        if (settings.flags & AETHER_DISPLAY_SUBMIT_APPEND) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
        struct buffer_reference *ref =
            uhashmap_get(&connection->buffers, settings.buffer);
        struct buffer *buffer = ref ? ref->buffer : NULL;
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
        if ((!buffer || buffer->host) && control.arguments[0] != 0) {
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
            display.master = connection;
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
            display.master = connection;
        return;
    }
    case AETHER_DISPLAY_PRESENT: {
        if (control.arguments[0] > UINT32_MAX ||
            control.arguments[1] > UINT32_MAX ||
            control.arguments[2] > UINT32_MAX ||
            control.arguments[3] > UINT32_MAX ||
            control.arguments[4] > UINT32_MAX) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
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
    case AETHER_DISPLAY_SELECT_RENDERER:
    case AETHER_DISPLAY_CAPSET: {
        const struct display_renderer *r =
            renderer((uint32_t)control.arguments[0]);
        if (!r || control.arguments[0] > UINT32_MAX) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        if (control.operation == AETHER_DISPLAY_SELECT_RENDERER) {
            if (connection->program && connection->program->renderer != r->id) {
                answer(connection, AETHER_BUSY, NULL);
                return;
            }
            connection->renderer = r->id;
            answer(connection,
                   ensure_context(connection) ? AETHER_OK
                                              : AETHER_NOT_SUPPORTED,
                   NULL);
            return;
        }
        out[0] = r->version;
        out[1] = r->bytes;
        out[2] = r->mapped;
        out[3] = r->id;
        connection->response.capability = r->description;
        connection->response.length = r->mapped;
        connection->response.rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ;
        answer(connection, AETHER_OK, out);
        return;
    }
    case AETHER_DISPLAY_ALLOCATE: {
        struct aether_display_allocation request;
        memcpy(&request, control.arguments, sizeof(request));
        if (!request.size || request.size > SIZE_MAX - (AETHER_PAGE_SIZE - 1) ||
            request.flags &
                ~(AETHER_DISPLAY_MAPPABLE | AETHER_DISPLAY_SHAREABLE)) {
            answer(connection, AETHER_INVALID, NULL);
            return;
        }
        uint32_t context = ensure_context(connection);
        if (!context) {
            answer(connection, AETHER_NOT_SUPPORTED, NULL);
            return;
        }
        struct buffer *buffer = allocate_buffer();
        if (!buffer) {
            answer(connection, AETHER_NO_MEMORY, NULL);
            return;
        }
        request.size = round_to_page((size_t)request.size);
        buffer->resource = next_resource++;
        buffer->size = (size_t)request.size;
        buffer->host = true;
        buffer->used = true;
        int result =
            display_device_allocate(&display.device, context, buffer->resource,
                                    &request, &buffer->memory);
        if (result) {
            ufree(buffer);
            answer(connection, result, NULL);
            return;
        }
        publish_buffer(buffer);
        result = retain_buffer(connection, buffer);
        if (result) {
            destroy_buffer(buffer);
            answer(connection, result, NULL);
            return;
        }
        out[0] = buffer->resource;
        out[1] = buffer->size;
        if (buffer->memory) {
            connection->response.capability = buffer->memory;
            connection->response.length = buffer->size;
            connection->response.rights =
                AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE;
        }
        answer(connection, AETHER_OK, out);
        return;
    }
    case AETHER_DISPLAY_PARAMETER: {
        /* What the machine is, one question at a time. */
        switch (control.arguments[0]) {
        case AETHER_DISPLAY_PARAM_3D_FEATURES:
            out[0] = display.device.info.renderer_count != 0;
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
            out[0] = display.device.info.host_visible != 0;
            break;
        case AETHER_DISPLAY_PARAM_CROSS_DEVICE:
            out[0] = 0;
            break;
        case AETHER_DISPLAY_PARAM_CONTEXT_INIT:
            out[0] = display.device.info.context_init;
            break;
        case AETHER_DISPLAY_PARAM_SUPPORTED_CAPSET_IDS:
            for (size_t i = 0; i < display.device.info.renderer_count; ++i) {
                uint32_t id = display.device.info.renderers[i].id;
                if (id < sizeof(out[0]) * 8)
                    out[0] |= UINT64_C(1) << id;
            }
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
        if (!display.device.info.boot_framebuffer ||
            (connection->role != AETHER_DISPLAY_CONSOLE &&
             connection->role != AETHER_DISPLAY_MASTER)) {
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
            return true;
        if (result != AETHER_OK || connection->closing) {
            connection->closing = true;
            connection->responding = false;
            return stream_busy(&connection->stream);
        }
        if (connection->response.capability &&
            (connection->operation == AETHER_DISPLAY_IDENTITY ||
             connection->operation == AETHER_DISPLAY_CAPTURE))
            aether_destroy_handle(connection->response.capability);
        connection->responding = false;
        connection->response = (struct aether_message){0};
    }
    return true;
}

/* An ordinary request is a barrier on its own stream. Consumers wait only
 * for the last writer of their image, even if its producer keeps drawing. */
static bool request_blocked(struct connection *connection) {
    struct aether_display_control control;
    memcpy(&control, connection->request.control, sizeof(control));
    if (stream_busy(&connection->stream))
        return true;
    if (control.operation == AETHER_DISPLAY_TRANSFER) {
        struct aether_display_transfer transfer;
        memcpy(&transfer, control.arguments, sizeof(transfer));
        struct buffer_reference *ref =
            uhashmap_get(&connection->buffers, transfer.buffer);
        struct buffer *buffer = ref ? ref->buffer : NULL;
        if (buffer && buffer->producer) {
            struct command_stream *writer = &buffer->producer->stream;
            if (!connection->read_barrier)
                connection->read_barrier = published(writer);
            return !writer->error &&
                   (writer->queued < connection->read_barrier ||
                    buffer->last_write > writer->completed);
        }
    }
    return false;
}

static bool poll_connection(struct connection *connection) {
    collect_stream(connection);
    if (connection->closing && !connection->responding)
        return stream_busy(&connection->stream);
    if (connection->stage != STAGE_IDLE || connection->responding)
        return true;
    struct aether_message *request = &connection->request;
    if (!connection->waiting) {
        struct aether_completion completion;
        aether_handle_t memory;
        int result = aether_queue_receive(connection->requests.queue,
                                          connection->requests.mapping,
                                          &completion, &memory);
        if (result != AETHER_OK)
            return stream_busy(&connection->stream) ||
                   (result == AETHER_BUSY &&
                    aether_channel_status(connection->reply) == AETHER_OK);
        connection->read_barrier = 0;
        connection->response.cookie = completion.cookie;
        request->capability = memory;
        request->control_length = completion.control_length;
        memcpy(request->control, completion.control, sizeof(request->control));
    }
    connection->waiting = request_blocked(connection);
    if (!connection->waiting) {
        serve(connection, request);
        if (request->capability)
            (void)aether_destroy_handle(request->capability);
    }
    return true;
}

static void remove_connection(struct connection **link) {
    struct connection *connection = *link;
    *link = connection->next;
    close_connection(connection);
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
        bootstrap->size < sizeof(*bootstrap) || bootstrap->ddi == 0 ||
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
        static const char absent[] = "display: no GPU device\n";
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

    struct uwait_set waits = {0};
    int64_t delay = 0;
    for (;;) {
        for (struct connection **link = &display.connections; *link != NULL;) {
            if (!poll_connection(*link))
                remove_connection(link);
            else
                link = &(*link)->next;
        }
        poll_endpoint();
        if (display_device_pending(&display.device))
            (void)display_device_poll(&display.device);
        /* Send completions in this pass; retry backpressure with a deadline. */
        bool parked = false;
        bool owed = false;
        const struct aether_queue_header *recent = NULL;
        uwait_reset(&waits);
        if (uwait_add(&waits, display.queue, AETHER_QUEUE_WAIT_NEXT))
            return AETHER_NO_MEMORY;
        for (struct connection **link = &display.connections; *link != NULL;) {
            struct connection *connection = *link;
            if (connection->responding) {
                if (!flush_response(connection)) {
                    remove_connection(link);
                    continue;
                }
                if (!connection->responding)
                    recent = connection->requests.mapping;
            }
            dispatch_stream(connection);
            link = &connection->next;
            struct command_stream *stream = &connection->stream;
            if (stream_busy(stream))
                parked = true;
            if (stream->port.queue && !stream->next.length && !stream->error &&
                uwait_add(&waits, stream->port.queue, AETHER_QUEUE_WAIT_NEXT))
                return AETHER_NO_MEMORY;
            if (connection->stage != STAGE_IDLE || connection->waiting ||
                connection->closing) {
                parked = true;
                continue;
            }
            if (connection->responding)
                owed = true;
            else if (uwait_add(&waits, connection->requests.queue,
                               AETHER_QUEUE_WAIT_NEXT))
                return AETHER_NO_MEMORY;
        }
        collect_buffers();
        if (display.retiring && !parked && !owed) {
            while (display.connections != NULL)
                remove_connection(&display.connections);
            if (boot_buffer != NULL) {
                destroy_buffer(boot_buffer);
                boot_buffer = NULL;
            }
            collect_buffers();
            uwait_destroy(&waits);
            display_device_stop(&display.device);
            static const char released[] =
                "simple: boot framebuffer released\n";
            log_text(AETHER_LOG_INFO, released, sizeof(released) - 1);
            return AETHER_OK;
        }
        if (!parked)
            delay = 0;
        if (recent != NULL && !parked && aether_online_cpus() > 1) {
            unsigned int spin = 0;
            while (spin < AETHER_IPC_SPIN && !aether_queue_pending(recent)) {
                ++spin;
                aether_cpu_relax();
            }
            if (aether_queue_pending(recent))
                continue;
        }
        uint64_t deadline = AETHER_WAIT_FOREVER;
        if (parked || owed) {
            int64_t interval = parked ? delay : COMMAND_POLL_NS;
            deadline =
                (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + interval);
            if (parked && delay < COMMAND_POLL_NS) {
                delay = (delay + 1) * 2;
                if (delay > COMMAND_POLL_NS)
                    delay = COMMAND_POLL_NS;
            }
        }
        (void)uwait_until(&waits, deadline);
    }
}
