/* The Direct Rendering Manager, over the display protocol. */

#include <drmdrv.h>
#include <drmioctl.h>
#include <aether/boot.h>
#include <aether/lock.h>
#include <aether/ring.h>
#include <aether/monitor.h>
#include <aether/umalloc.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* Answers to the requests this file makes. */
#define REPLY_QUEUE_CAPACITY 8U

/* How long to wait for an answer before deciding the server is not coming back.
 */
#define REPLY_TIMEOUT_NS INT64_C(2000000000)

struct drmdrv_buffer *drmdrv_buffer_lookup(struct drmdrv *drm,
                                           uint32_t handle) {
    return uhashmap_get(&drm->handles, handle);
}

static struct drmdrv_buffer *buffer_with_identifier(struct drmdrv *drm,
                                                    uint32_t identifier) {
    return uhashmap_get(&drm->identifiers, identifier);
}

static struct drmdrv_buffer *allocate_buffer(struct drmdrv *drm,
                                             uint64_t size) {
    size_t pages = (size_t)(size / AETHER_PAGE_SIZE);
    if (pages == 0 || drm->handles.count == SIZE_MAX ||
        pages > SIZE_MAX - drm->pages.count)
        return NULL;
    size_t count = drm->identifiers.count + 1;
    if (!uhashmap_reserve(&drm->handles, count) ||
        !uhashmap_reserve(&drm->native_framebuffers, count) ||
        !uhashmap_reserve(&drm->identifiers, count) ||
        !uhashmap_reserve(&drm->resources, count) ||
        !uhashmap_reserve(&drm->pages, drm->pages.count + pages))
        return NULL;
    return ucalloc(1, sizeof(struct drmdrv_buffer));
}

static void publish_buffer(struct drmdrv *drm, struct drmdrv_buffer *buffer) {
    (void)uhashmap_put(&drm->handles, buffer->handle, buffer);
    buffer->handle_open = true;
    (void)uhashmap_put(&drm->native_framebuffers, buffer->framebuffer, buffer);
    (void)uhashmap_put(&drm->identifiers, buffer->identifier, buffer);
    for (size_t offset = 0; offset < buffer->size; offset += AETHER_PAGE_SIZE)
        (void)uhashmap_put(
            &drm->pages, (buffer->address + offset) / AETHER_PAGE_SIZE, buffer);
    if (buffer->resource != 0)
        (void)uhashmap_put(&drm->resources, buffer->resource, buffer);
    buffer->next = drm->buffers;
    if (buffer->next != NULL)
        buffer->next->previous = buffer;
    drm->buffers = buffer;
}

static void unpublish_buffer(struct drmdrv *drm, struct drmdrv_buffer *buffer) {
    (void)uhashmap_remove(&drm->handles, buffer->handle);
    (void)uhashmap_remove(&drm->native_framebuffers, buffer->framebuffer);
    (void)uhashmap_remove(&drm->identifiers, buffer->identifier);
    for (size_t offset = 0; offset < buffer->size; offset += AETHER_PAGE_SIZE)
        (void)uhashmap_remove(&drm->pages,
                              (buffer->address + offset) / AETHER_PAGE_SIZE);
    if (buffer->resource != 0)
        (void)uhashmap_remove(&drm->resources, buffer->resource);
    if (buffer->previous != NULL)
        buffer->previous->next = buffer->next;
    else
        drm->buffers = buffer->next;
    if (buffer->next != NULL)
        buffer->next->previous = buffer->previous;
    ufree(buffer);
}

/* Gives one buffer record back to the display server. */
static int discard_buffer(struct drmdrv *drm, struct drmdrv_buffer *buffer);

/* --- The reply queue ------------------------------------------------------ */

/* Takes the next answer off the queue. */
static int take(struct drmdrv *drm, struct aether_display_control *control,
                aether_handle_t *capability, uint64_t deadline) {
    for (;;) {
        struct aether_completion completion;
        int result = aether_queue_receive(
            drm->queue, (const struct aether_queue_header *)drm->mapping,
            &completion, capability);
        if (result == AETHER_BUSY) {
            if (deadline == 0)
                return AETHER_BUSY;
            aether_handle_t session = drm->session;
            if (session != 0 && aether_channel_status(session) != AETHER_OK)
                return AETHER_CLOSED;
            result = aether_queue_wait(
                drm->queue, (const struct aether_queue_header *)drm->mapping,
                deadline);
            if (result != AETHER_OK)
                return result;
            continue;
        }
        if (result != AETHER_OK)
            return result;
        return aether_display_decode(&completion, control);
    }
}

/* A flip the device has finished. */
static void finish_flip(struct drmdrv *drm, int status) {
    if (drm->pending_flip == 0)
        return;
    if (status == AETHER_OK) {
        for (size_t index = 0; index < drm->crtc_count; ++index) {
            struct drmdrv_crtc *state = &drm->crtcs[index];
            if (state->used && state->id == drm->pending_crtc) {
                state->framebuffer = drm->pending_flip;
                state->active = true;
                break;
            }
        }
    }
    /* A flip reserves room before it is submitted. Its completion therefore
     * cannot be silently lost when a reader is slow. */
    size_t index = (drm->event_head + drm->event_count) % drm->event_capacity;
    struct drmdrv_event *event = &drm->events[index];
    event->status = status;
    event->type = 2U; /* DRM_EVENT_FLIP_COMPLETE */
    event->user_data = drm->pending_user_data;
    event->sequence = drm->flip_sequence++;
    event->crtc = drm->pending_crtc;
    /* When the frame reached the screen. */
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    event->tv_sec =
        now < 0 ? 0 : (uint32_t)((uint64_t)now / UINT64_C(1000000000));
    event->tv_usec =
        now < 0 ? 0 : (uint32_t)(((uint64_t)now % UINT64_C(1000000000)) / 1000);
    ++drm->event_count;
    drm->pending_flip = 0;
    drm->pending_user_data = 0;
    drm->pending_crtc = 0;
}

/* Waits for the answer to the request named by `operation`. */
static int await(struct drmdrv *drm, uint32_t operation,
                 struct aether_display_control *control,
                 aether_handle_t *capability) {
    uint64_t deadline =
        (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + REPLY_TIMEOUT_NS);
    for (;;) {
        int result = take(drm, control, capability, deadline);
        if (result != AETHER_OK)
            return result;
        if (control->operation != operation) {
            if (control->operation == AETHER_DISPLAY_SCANOUT ||
                control->operation == AETHER_DISPLAY_PRESENT)
                finish_flip(drm, control->status);
            if (*capability != 0) {
                (void)aether_destroy_handle(*capability);
                *capability = 0;
            }
            continue;
        }
        return AETHER_OK;
    }
}

static int ask(struct drmdrv *drm, uint32_t operation,
               const uint64_t *arguments,
               struct aether_display_control *control,
               aether_handle_t *capability) {
    *capability = 0;
    int result = aether_display_request(drm->session, operation, 0, arguments);
    if (result != AETHER_OK)
        return result;
    result = await(drm, operation, control, capability);
    if (!result && !control->status)
        drm->completed = drm->queued;
    return result;
}

/* The same, with a memory object travelling beside the numbers. */
static int ask_memory(struct drmdrv *drm, uint32_t operation,
                      aether_handle_t memory, uint64_t length,
                      struct aether_display_control *control) {
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    int result = aether_display_request_memory(drm->session, operation, memory,
                                               length, 0, arguments);
    if (result != AETHER_OK)
        return result;
    aether_handle_t ignored = 0;
    result = await(drm, operation, control, &ignored);
    if (ignored != 0)
        (void)aether_destroy_handle(ignored);
    return result;
}

/* --- Opening -------------------------------------------------------------- */

static void read_screen(struct drmdrv *drm,
                        const struct aether_display_control *control) {
    drm->scanouts = (uint32_t)control->arguments[0];
    drm->width = (uint32_t)control->arguments[1];
    drm->height = (uint32_t)control->arguments[2];
    drm->format = (uint32_t)control->arguments[3];
    drm->max_stream_bytes = (uint32_t)control->arguments[4];
    drm->boot_framebuffer =
        (control->arguments[5] & AETHER_DISPLAY_BOOT_FRAMEBUFFER) != 0;
    drm->staged_scanout =
        (control->arguments[5] & AETHER_DISPLAY_STAGED_SCANOUT) != 0;
}

int drmdrv_open(struct drmdrv *drm, aether_handle_t endpoint, uint64_t cookie) {
    return drmdrv_open_for(drm, endpoint, cookie, 0, AETHER_DISPLAY_MASTER);
}

int drmdrv_open_for(struct drmdrv *drm, aether_handle_t endpoint,
                    uint64_t cookie, uint64_t program, uint32_t role) {
    if (drm == NULL || endpoint == 0)
        return AETHER_INVALID;
    *drm = (struct drmdrv){0};
    drm->endpoint = endpoint;
    int64_t queue = aether_queue_create(REPLY_QUEUE_CAPACITY);
    if (queue < 0)
        return (int)queue;
    drm->queue = (aether_handle_t)queue;
    int64_t address = aether_queue_map(drm->queue, 0, 0);
    if (address < 0) {
        (void)aether_destroy_handle(drm->queue);
        drm->queue = 0;
        return (int)address;
    }
    drm->mapping = (uintptr_t)address;
    int64_t channel = aether_channel_create(drm->queue);
    if (channel < 0) {
        drmdrv_close(drm);
        return (int)channel;
    }
    int result =
        program ? aether_display_connect_for(endpoint, (aether_handle_t)channel,
                                             role, cookie, program)
                : aether_display_connect(endpoint, (aether_handle_t)channel,
                                         role, cookie);
    (void)aether_destroy_handle((aether_handle_t)channel);
    if (result != AETHER_OK) {
        drmdrv_close(drm);
        return result;
    }
    /* The connection itself is what is being waited for, so the wait goes to
     * the endpoint: until the answer arrives there is no session to ask about.
     */
    struct aether_display_control control;
    aether_handle_t session = 0;
    uint64_t deadline =
        (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + REPLY_TIMEOUT_NS);
    result = take(drm, &control, &session, deadline);
    if (result != AETHER_OK) {
        drmdrv_close(drm);
        return result;
    }
    if (control.status != AETHER_OK) {
        if (session != 0)
            (void)aether_destroy_handle(session);
        drmdrv_close(drm);
        return control.status;
    }
    if (session == 0) {
        drmdrv_close(drm);
        return AETHER_INVALID;
    }
    drm->session = session;
    read_screen(drm, &control);

    /* The names DRM hands out start at one so that zero keeps meaning "none",
     * and the CRTC exists whether or not anything is on it -- a compositor asks
     * what is there before it decides what to show. */
    drm->crtcs = ucalloc(1, sizeof(*drm->crtcs));
    if (drm->crtcs == NULL) {
        drmdrv_close(drm);
        return AETHER_NO_MEMORY;
    }
    drm->crtc_count = 1;
    drm->crtcs[0] = (struct drmdrv_crtc){.used = true, .id = DRMDRV_CRTC_ID};
    drm->next_handle = 1;
    drm->next_mmap_offset = AETHER_PAGE_SIZE;
    drm->next_framebuffer = DRMDRV_FIRST_FRAMEBUFFER_ID;
    drm->flip_sequence = 1;
    return AETHER_OK;
}

void drmdrv_close(struct drmdrv *drm) {
    if (drm == NULL)
        return;
    while (drm->registered_framebuffers != NULL) {
        struct drmdrv_framebuffer *record = drm->registered_framebuffers;
        drm->registered_framebuffers = record->next;
        ufree(record);
    }
    while (drm->buffers != NULL) {
        struct drmdrv_buffer *buffer = drm->buffers;
        if (buffer->address != 0)
            (void)aether_unmap(0, buffer->address, (size_t)buffer->size);
        if (buffer->memory != 0)
            (void)aether_destroy_handle(buffer->memory);
        unpublish_buffer(drm, buffer);
    }
    /* The scratch command buffer is this library's own and not in the table, so
     * it is not reached by the walk above; it is still memory the display
     * server made and is given back here for the same reason the buffers are.
     */
    if (drm->scratch.used)
        (void)discard_buffer(drm, &drm->scratch);
    if (drm->mapping != 0) {
        const struct aether_queue_header *header =
            (const struct aether_queue_header *)drm->mapping;
        (void)aether_unmap(0, drm->mapping, header->mapping_size);
    }
    if (drm->queue != 0)
        (void)aether_destroy_handle(drm->queue);
    /* The session is a capability the server handed over, and destroying it is
     * how the server is told the compositor is gone: it takes the screen back
     * and gives it to whatever was waiting for it. */
    if (drm->progress)
        (void)aether_unmap(0, (uintptr_t)drm->progress, AETHER_PAGE_SIZE);
    if (drm->command_channel)
        (void)aether_destroy_handle(drm->command_channel);
    if (drm->session != 0)
        (void)aether_destroy_handle(drm->session);
    ufree(drm->crtcs);
    ufree(drm->events);
    uhashmap_destroy(&drm->handles);
    uhashmap_destroy(&drm->framebuffers);
    uhashmap_destroy(&drm->native_framebuffers);
    uhashmap_destroy(&drm->identifiers);
    uhashmap_destroy(&drm->resources);
    uhashmap_destroy(&drm->pages);
    *drm = (struct drmdrv){0};
}

/* --- The mode objects ----------------------------------------------------- */

int drmdrv_screen(struct drmdrv *drm, uint32_t *width, uint32_t *height,
                  uint32_t *format, uint32_t *scanouts) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    /* Asked rather than remembered: the screen is the host's window, and the
     * host resizes it whenever it likes. */
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_INFO, arguments, &control, &capability);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK)
        return control.status;
    read_screen(drm, &control);
    if (width != NULL)
        *width = drm->width;
    if (height != NULL)
        *height = drm->height;
    if (format != NULL)
        *format = drm->format;
    if (scanouts != NULL)
        *scanouts = drm->scanouts;
    return AETHER_OK;
}

/* --- The renderer --------------------------------------------------------- */

static int request_status(struct drmdrv *drm, uint32_t op, uint32_t value) {
    if (!drm || !drm->session)
        return AETHER_INVALID;
    uint64_t args[AETHER_DISPLAY_SLOTS] = {value};
    struct aether_display_control control;
    aether_handle_t reply = 0;
    int result = ask(drm, op, args, &control, &reply);
    if (reply)
        aether_destroy_handle(reply);
    return result ? result : control.status;
}

int drmdrv_select_renderer(struct drmdrv *drm, uint32_t selector) {
    return request_status(drm, AETHER_DISPLAY_SELECT_RENDERER, selector);
}

int drmdrv_release(struct drmdrv *drm, struct drmdrv_allocation *allocation) {
    if (!allocation || !allocation->resource)
        return AETHER_INVALID;
    if (allocation->mapping)
        aether_unmap(0, (uintptr_t)allocation->mapping, allocation->size);
    uint32_t resource = allocation->resource;
    *allocation = (struct drmdrv_allocation){0};
    return request_status(drm, AETHER_DISPLAY_DESTROY, resource);
}

int drmdrv_allocate(struct drmdrv *drm,
                    const struct aether_display_allocation *settings,
                    struct drmdrv_allocation *out) {
    if (!drm || !drm->session || !settings || !out)
        return AETHER_INVALID;
    uint64_t args[AETHER_DISPLAY_SLOTS] = {0};
    memcpy(args, settings, sizeof(*settings));
    struct aether_display_control control;
    aether_handle_t handle = 0;
    int status = ask(drm, AETHER_DISPLAY_ALLOCATE, args, &control, &handle);
    if (!status)
        status = control.status;
    if (status) {
        if (handle)
            aether_destroy_handle(handle);
        return status;
    }
    *out =
        (struct drmdrv_allocation){.resource = (uint32_t)control.arguments[0],
                                   .size = (size_t)control.arguments[1]};
    if (handle) {
        int64_t address = aether_map_any(0, handle, 0, out->size,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        aether_destroy_handle(handle);
        if (address < 0)
            status = (int)address;
        else
            out->mapping = (void *)(uintptr_t)address;
    } else if (settings->flags & AETHER_DISPLAY_MAPPABLE) {
        status = AETHER_FAULT;
    }
    if (status)
        drmdrv_release(drm, out);
    return status;
}

int drmdrv_capset(struct drmdrv *drm, uint32_t selector,
                  struct drmdrv_renderer *info, void *blob, size_t length,
                  size_t *written) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    if (written != NULL)
        *written = 0;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {selector};
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_CAPSET, arguments, &control, &capability);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return control.status;
    }
    /* What the server answers with is both the description and the memory it
     * landed in, and the two have to agree: the memory is a whole number of
     * pages because that is what memory is made of, and the description is
     * however long the device said. */
    struct drmdrv_renderer found = {.id = (uint32_t)control.arguments[3],
                                    .version = (uint32_t)control.arguments[0],
                                    .bytes = (uint32_t)control.arguments[1]};
    size_t mapped = (size_t)control.arguments[2];
    if (capability == 0 || mapped < found.bytes) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return AETHER_FAULT;
    }
    if (info != NULL)
        *info = found;
    if (written != NULL)
        *written = found.bytes;
    if (blob != NULL && length != 0) {
        int64_t address =
            aether_map_any(0, capability, 0, mapped, AETHER_PROT_READ);
        if (address < 0) {
            (void)aether_destroy_handle(capability);
            return (int)address;
        }
        size_t copying = length < found.bytes ? length : found.bytes;
        if (drm->copy_out)
            result = drm->copy_out((uintptr_t)blob,
                                   (const void *)(uintptr_t)address, copying);
        else
            memcpy(blob, (const void *)(uintptr_t)address, copying);
        (void)aether_unmap(0, (uint64_t)address, mapped);
    }
    (void)aether_destroy_handle(capability);
    return result;
}

/* What the device is, asked once and kept. */
int drmdrv_identity(struct drmdrv *drm, struct aether_display_identity *out) {
    if (drm == NULL || drm->session == 0 || out == NULL)
        return AETHER_INVALID;
    if (drm->identified) {
        *out = drm->identity;
        return AETHER_OK;
    }
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_IDENTITY, arguments, &control, &capability);
    if (result != AETHER_OK) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return result;
    }
    size_t wanted = sizeof(*out);
    size_t mapped = (size_t)control.arguments[0];
    if (control.status != AETHER_OK || capability == 0 || mapped < wanted) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return control.status != AETHER_OK ? control.status : AETHER_FAULT;
    }
    int64_t address =
        aether_map_any(0, capability, 0, mapped, AETHER_PROT_READ);
    if (address < 0) {
        (void)aether_destroy_handle(capability);
        return (int)address;
    }
    memcpy(out, (const void *)(uintptr_t)address, wanted);
    (void)aether_unmap(0, (uint64_t)address, mapped);
    (void)aether_destroy_handle(capability);
    drm->identity = *out;
    drm->identified = true;
    return AETHER_OK;
}

int drmdrv_parameter(struct drmdrv *drm, uint32_t parameter, uint64_t *value) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    if (value != NULL)
        *value = 0;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {parameter, 0, 0, 0, 0, 0};
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_PARAMETER, arguments, &control, &capability);
    /* Nothing here carries a memory object, so anything the server sent back
     * other than the number is a reply to a question nobody asked -- destroyed
     * rather than ignored, because a handle that reaches this process and is
     * not accounted for is a handle nobody will ever release. */
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK)
        return control.status;
    if (value != NULL)
        *value = control.arguments[0];
    return AETHER_OK;
}

int drmdrv_resource(struct drmdrv *drm,
                    const struct aether_display_resource *settings,
                    uint32_t *resource) {
    if (drm == NULL || drm->session == 0 || settings == NULL)
        return AETHER_INVALID;
    if (resource != NULL)
        *resource = 0;
    /* The parameters are a struct written into the slots, which is how a
     * request with more than six numbers travels: the two are the same size and
     * the assertion beside the struct is what keeps that so. */
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    memcpy(arguments, settings, sizeof(*settings));
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_RESOURCE, arguments, &control, &capability);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK)
        return control.status;
    uint32_t made = (uint32_t)control.arguments[0];
    /* Written down against the buffer as well as returned, because the two
     * names are the same memory and a caller may come back holding either. */
    struct drmdrv_buffer *buffer =
        buffer_with_identifier(drm, settings->buffer);
    if (buffer != NULL) {
        if (buffer->resource != 0)
            (void)uhashmap_remove(&drm->resources, buffer->resource);
        (void)uhashmap_put(&drm->resources, made, buffer);
        buffer->resource = made;
    }
    if (resource != NULL)
        *resource = made;
    return AETHER_OK;
}

int drmdrv_transfer(struct drmdrv *drm,
                    const struct aether_display_transfer *settings) {
    if (drm == NULL || drm->session == 0 || settings == NULL)
        return AETHER_INVALID;
    /* Copied into the slots for the same reason the resource was: the request
     * is ten numbers and the slots are six, and the struct is the shape both
     * ends read them by. */
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    memcpy(arguments, settings, sizeof(*settings));
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_TRANSFER, arguments, &control, &capability);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result != AETHER_OK)
        return result;
    /* Nothing comes back but the status. */
    return control.status;
}

/* The first queued frame obtains its own IPC channel. Its packets carry
 * only command ranges and image IDs; the actual bytes stay in DMA memory. */
static int queue_stream(struct drmdrv *drm,
                        const struct aether_display_submit *settings) {
    if (!settings->length ||
        (!settings->output &&
         !(settings->flags & AETHER_DISPLAY_SUBMIT_FENCE)) ||
        !settings->buffer || ((settings->length | settings->offset) & 3U))
        return AETHER_INVALID;
    if (settings->length > drm->max_stream_bytes || drm->queued == UINT64_MAX)
        return AETHER_LIMIT;
    if (!drm->command_channel) {
        uint64_t args[AETHER_DISPLAY_SLOTS] = {0};
        struct aether_display_control reply;
        aether_handle_t channel = 0;
        int status = ask(drm, AETHER_DISPLAY_STREAM, args, &reply, &channel);
        if (status || reply.status || !channel) {
            if (channel)
                (void)aether_destroy_handle(channel);
            return status         ? status
                   : reply.status ? reply.status
                                  : AETHER_INVALID;
        }
        drm->command_channel = channel;
    }
    if (!drm->progress && (settings->flags & AETHER_DISPLAY_SUBMIT_FENCE)) {
        uint64_t args[AETHER_DISPLAY_SLOTS] = {AETHER_DISPLAY_STREAM_PROGRESS};
        struct aether_display_control reply;
        aether_handle_t memory = 0;
        int status = ask(drm, AETHER_DISPLAY_STREAM, args, &reply, &memory);
        if (!status && !reply.status && memory) {
            int64_t address =
                aether_map_any(0, memory, 0, AETHER_PAGE_SIZE,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (address >= 0)
                drm->progress = (void *)(uintptr_t)address;
        }
        if (memory)
            aether_destroy_handle(memory);
        if (!drm->progress) {
            struct aether_display_submit sync = *settings;
            sync.flags = AETHER_DISPLAY_SUBMIT_FENCE;
            return drmdrv_submit(drm, &sync);
        }
    }
    struct aether_message message = {.cookie = drm->queued + 1,
                                     .control_length = sizeof(*settings)};
    memcpy(message.control, settings, sizeof(*settings));
    int status = aether_channel_send(drm->command_channel, &message);
    if (status == AETHER_BUSY) {
        /* No part of a failed send is visible. Apply backpressure via the
         * control queue before retrying, without doubling the submission. */
        const struct aether_display_submit sync = {
            .flags = AETHER_DISPLAY_SUBMIT_DRAIN};
        status = drmdrv_submit(drm, &sync);
        if (!status)
            status = aether_channel_send(drm->command_channel, &message);
    }
    if (!status)
        drm->queued++;
    return status;
}

int drmdrv_wait_sequence(struct drmdrv *drm, uint64_t sequence,
                         uint64_t timeout) {
    struct aether_display_progress *p = drm->progress;
    if (!p)
        return sequence <= drm->completed ? AETHER_OK : AETHER_BUSY;
    uint64_t deadline = AETHER_WAIT_FOREVER;
    if (timeout && timeout != AETHER_WAIT_FOREVER) {
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (timeout < UINT64_MAX - now)
            deadline = now + timeout;
    }
    for (;;) {
        uint32_t seen = atomic_load_explicit(&p->changed, memory_order_acquire);
        uint64_t done =
            atomic_load_explicit(&p->completed, memory_order_acquire);
        int error = atomic_load_explicit(&p->error, memory_order_acquire);
        if (error || done >= sequence)
            return error;
        if (!timeout)
            return AETHER_BUSY;
        uint32_t armed = seen | AETHER_RING_WAITERS;
        if (!atomic_compare_exchange_strong(&p->changed, &seen, armed))
            continue;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= deadline)
            return AETHER_TIMED_OUT;
        uint64_t until = deadline - now > REPLY_TIMEOUT_NS
                             ? now + REPLY_TIMEOUT_NS
                             : deadline;
        int result = aether_futex_wait((uint32_t *)&p->changed, armed, until);
        if (result == AETHER_TIMED_OUT) {
            if (aether_channel_status(drm->session) != AETHER_OK)
                return AETHER_CLOSED;
        } else if (result && result != AETHER_BUSY &&
                   result != AETHER_INTERRUPTED)
            return result;
    }
}

int drmdrv_submit(struct drmdrv *drm,
                  const struct aether_display_submit *settings) {
    if (!drm || !drm->session || !settings)
        return AETHER_INVALID;
    if (settings->flags & AETHER_DISPLAY_SUBMIT_APPEND)
        return queue_stream(drm, settings);
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    memcpy(arguments, settings, sizeof(*settings));
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_SUBMIT, arguments, &control, &capability);
    if (capability)
        (void)aether_destroy_handle(capability);
    return result ? result : control.status;
}

int drmdrv_map(struct drmdrv *drm, uint32_t handle, uint64_t *offset) {
    if (drm == NULL || offset == NULL)
        return AETHER_INVALID;
    struct drmdrv_buffer *buffer = drmdrv_buffer_lookup(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    if (drm->copy_out) {
        if (!buffer->mmap_offset) {
            if (buffer->size > UINT64_MAX - drm->next_mmap_offset)
                return AETHER_LIMIT;
            buffer->mmap_offset = drm->next_mmap_offset;
            drm->next_mmap_offset += buffer->size;
        }
        *offset = buffer->mmap_offset;
    } else {
        *offset = buffer->address;
    }
    return AETHER_OK;
}

/* --- Buffers -------------------------------------------------------------- */

/* Tell the display server that a buffer it has just made is not going to be
 * kept, and give up what came with it. */
static void abandon_buffer(struct drmdrv *drm,
                           const struct aether_display_control *created,
                           aether_handle_t memory) {
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {
        created->arguments[0], 0, 0, 0, 0, 0};
    struct aether_display_control control;
    aether_handle_t capability = 0;
    (void)ask(drm, AETHER_DISPLAY_DESTROY, arguments, &control, &capability);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (memory != 0)
        (void)aether_destroy_handle(memory);
}

int drmdrv_buffer_create(struct drmdrv *drm, uint32_t width, uint32_t height,
                         uint32_t format, struct drmdrv_buffer *out,
                         void **pixels) {
    return drmdrv_buffer_create_sized(drm, width, height, format, 0, out,
                                      pixels);
}

int drmdrv_buffer_create_sized(struct drmdrv *drm, uint32_t width,
                               uint32_t height, uint32_t format,
                               uint64_t minimum_size, struct drmdrv_buffer *out,
                               void **pixels) {
    if (drm == NULL || drm->session == 0 || width == 0 || height == 0)
        return AETHER_INVALID;
    /* Four bytes a pixel is what both formats this device has are made of, and
     * the server works the stride out itself -- asking for a stride is not
     * something the display protocol offers, and a compositor that wanted one
     * would be asking for padding it has no reason to want. */
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {width,        height, format,
                                                minimum_size, 0,      0};
    struct aether_display_control control;
    aether_handle_t memory = 0;
    int result = ask(drm, AETHER_DISPLAY_CREATE, arguments, &control, &memory);
    if (result != AETHER_OK) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        return result;
    }
    if (control.status != AETHER_OK) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        return control.status;
    }
    if (memory == 0)
        return AETHER_INVALID;
    uint64_t size = control.arguments[2];
    struct drmdrv_buffer *buffer = allocate_buffer(drm, size);
    if (buffer == NULL) {
        abandon_buffer(drm, &control, memory);
        return AETHER_NO_MEMORY;
    }
    int64_t mapped = aether_map_any(0, memory, 0, (size_t)size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped < 0) {
        abandon_buffer(drm, &control, memory);
        ufree(buffer);
        return (int)mapped;
    }
    *buffer =
        (struct drmdrv_buffer){.used = true,
                               .handle = drm->next_handle++,
                               .framebuffer = drm->next_framebuffer++,
                               .width = width,
                               .height = height,
                               .pitch = (uint32_t)control.arguments[1],
                               .size = size,
                               .memory = memory,
                               .address = (uintptr_t)mapped,
                               .identifier = (uint32_t)control.arguments[0]};
    /* Depth and bits are the same pair in every format this device has: the
     * fourth byte is either ignored or alpha, and neither changes what a
     * compositor has to put in the first three. */
    buffer->bits = 32;
    buffer->depth = format == AETHER_DISPLAY_FORMAT_XRGB8888 ||
                            format == AETHER_DISPLAY_FORMAT_XBGR8888
                        ? 24U
                        : 32U;
    publish_buffer(drm, buffer);
    if (out != NULL)
        *out = *buffer;
    if (pixels != NULL)
        *pixels = (void *)(uintptr_t)mapped;
    return AETHER_OK;
}

struct drmdrv_image {
    struct drmdrv drm;
    struct aether_display_transfer readback;
    struct ulock lock;
};

struct image_lookup {
    struct drmdrv_image *image;
    aether_handle_t memory;
    size_t length;
};

static int find_image(void *data, const char *name, aether_handle_t endpoint) {
    (void)name;
    struct image_lookup *query = data;
    struct drmdrv_image *image = query->image;
    struct drmdrv *drm = &image->drm;
    if (drmdrv_open_for(drm, endpoint, 1, 0, AETHER_DISPLAY_RENDER))
        return 0;
    struct aether_display_control reply;
    if (ask_memory(drm, AETHER_DISPLAY_HOLD, query->memory, query->length,
                   &reply) ||
        reply.status || !reply.arguments[AETHER_DISPLAY_IMPORT_SLOT_RESOURCE] ||
        reply.arguments[AETHER_DISPLAY_IMPORT_SLOT_SIZE] != query->length) {
        drmdrv_close(drm);
        return 0;
    }
    image->readback = (struct aether_display_transfer){
        .buffer =
            (uint32_t)reply.arguments[AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER],
        .direction = AETHER_DISPLAY_FROM_HOST,
        .w = (uint32_t)reply.arguments[AETHER_DISPLAY_IMPORT_SLOT_WIDTH],
        .h = (uint32_t)reply.arguments[AETHER_DISPLAY_IMPORT_SLOT_HEIGHT],
        .d = 1,
        .stride = (uint32_t)reply.arguments[AETHER_DISPLAY_IMPORT_SLOT_STRIDE]};
    return 1;
}

struct drmdrv_image *drmdrv_image_open(aether_handle_t memory, size_t length,
                                       struct drmdrv_image_info *info) {
    struct drmdrv_image *image = ucalloc(1, sizeof(*image));
    if (!image)
        return NULL;
    struct image_lookup query = {image, memory, length};
    if (ambus_visit(aether_entry_bootstrap()->endpoint, "display/", find_image,
                    &query) != 1) {
        ufree(image);
        return NULL;
    }
    const struct aether_display_transfer *box = &image->readback;
    if (!box->w || !box->h || box->w > box->stride / 4 ||
        box->h > length / box->stride) {
        drmdrv_image_close(image);
        return NULL;
    }
    ulock_init(&image->lock);
    if (info)
        *info = (struct drmdrv_image_info){box->w, box->h, box->stride};
    return image;
}

int drmdrv_image_acquire(struct drmdrv_image *image) {
    ulock_lock(&image->lock);
    int status = drmdrv_transfer(&image->drm, &image->readback);
    ulock_unlock(&image->lock);
    return status;
}

void drmdrv_image_close(struct drmdrv_image *image) {
    if (image) {
        drmdrv_close(&image->drm);
        ufree(image);
    }
}

int drmdrv_buffer_import(struct drmdrv *drm, aether_handle_t memory,
                         uint64_t length, struct drmdrv_buffer *out) {
    if (drm == NULL || drm->session == 0 || memory == 0 || length == 0)
        return AETHER_INVALID;
    struct aether_display_control control;
    int result =
        ask_memory(drm, AETHER_DISPLAY_IMPORT, memory, length, &control);
    if (result != AETHER_OK)
        return result;
    if (control.status != AETHER_OK)
        return control.status;
    struct drmdrv_buffer *existing = buffer_with_identifier(
        drm,
        (uint32_t)control.arguments[AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER]);
    if (existing != NULL) {
        if (!existing->handle_open) {
            if (!uhashmap_reserve(&drm->handles, drm->handles.count + 1))
                return AETHER_NO_MEMORY;
            existing->handle = drm->next_handle++;
            existing->handle_open = true;
            (void)uhashmap_put(&drm->handles, existing->handle, existing);
        }
        if (out != NULL)
            *out = *existing;
        (void)aether_destroy_handle(memory);
        return AETHER_OK;
    }
    uint64_t size = control.arguments[AETHER_DISPLAY_IMPORT_SLOT_SIZE];
    struct drmdrv_buffer *buffer = allocate_buffer(drm, size);
    if (buffer == NULL) {
        /* The memory is the caller's and stays the caller's -- there is no
         * capability here to give up -- but the row the server made for it is
         * not, and it is given back the same way. */
        abandon_buffer(drm, &control, 0);
        return AETHER_NO_MEMORY;
    }
    int64_t mapped = aether_map_any(0, memory, 0, (size_t)size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped == AETHER_DENIED)
        mapped = aether_map_any(0, memory, 0, (size_t)size, AETHER_PROT_READ);
    if (mapped < 0) {
        uint64_t arguments[AETHER_DISPLAY_SLOTS] = {
            control.arguments[AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER],
            0,
            0,
            0,
            0,
            0};
        struct aether_display_control ignored;
        aether_handle_t capability = 0;
        (void)ask(drm, AETHER_DISPLAY_DESTROY, arguments, &ignored,
                  &capability);
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        ufree(buffer);
        return (int)mapped;
    }
    *buffer = (struct drmdrv_buffer){
        .used = true,
        .handle = drm->next_handle++,
        .framebuffer = drm->next_framebuffer++,
        .width = (uint32_t)control.arguments[AETHER_DISPLAY_IMPORT_SLOT_WIDTH],
        .height =
            (uint32_t)control.arguments[AETHER_DISPLAY_IMPORT_SLOT_HEIGHT],
        .pitch = (uint32_t)control.arguments[AETHER_DISPLAY_IMPORT_SLOT_STRIDE],
        .size = size,
        .memory = memory,
        .address = (uintptr_t)mapped,
        .identifier =
            (uint32_t)control.arguments[AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER],
        .resource =
            (uint32_t)control.arguments[AETHER_DISPLAY_IMPORT_SLOT_RESOURCE]};
    /* The same pair `drmdrv_buffer_create` fills in, for the same reason: four
     * bytes a pixel is what every format this device has is made of, and the
     * fourth is either ignored or alpha. */
    buffer->bits = 32;
    buffer->depth = 32;
    publish_buffer(drm, buffer);
    if (out != NULL)
        *out = *buffer;
    return AETHER_OK;
}

void *drmdrv_buffer_pixels(struct drmdrv *drm, uint32_t handle) {
    struct drmdrv_buffer *buffer = drmdrv_buffer_lookup(drm, handle);
    return buffer != NULL ? (void *)buffer->address : NULL;
}

int drmdrv_buffer_memory(struct drmdrv *drm, uint32_t handle,
                         aether_handle_t *memory, uint64_t *size) {
    struct drmdrv_buffer *buffer = drmdrv_buffer_lookup(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    if (memory != NULL)
        *memory = buffer->memory;
    if (size != NULL)
        *size = buffer->size;
    return AETHER_OK;
}

/* Whether an address is a buffer's, and whether there is room there for what
 * the caller asked to map. */
bool drmdrv_buffer_mapped(struct drmdrv *drm, uintptr_t address, size_t size) {
    if (drm == NULL)
        return false;
    struct drmdrv_buffer *buffer =
        uhashmap_get(&drm->pages, address / AETHER_PAGE_SIZE);
    return buffer != NULL && buffer->address == address && buffer->size >= size;
}

bool drmdrv_buffer_containing(struct drmdrv *drm, uintptr_t address,
                              size_t length, struct drmdrv_buffer **out,
                              size_t *offset) {
    if (drm == NULL || length == 0)
        return false;
    struct drmdrv_buffer *buffer =
        uhashmap_get(&drm->pages, address / AETHER_PAGE_SIZE);
    if (buffer == NULL || address < buffer->address)
        return false;
    size_t delta = (size_t)(address - buffer->address);
    if (delta >= buffer->size || length > buffer->size - delta)
        return false;
    if (out != NULL)
        *out = buffer;
    if (offset != NULL)
        *offset = delta;
    return true;
}

/* Gives a buffer record back: the display server is told the memory is done
 * with, and the mapping and the capability the client holds go with it. */
static int discard_buffer(struct drmdrv *drm, struct drmdrv_buffer *buffer) {
    int result = AETHER_OK;
    if (buffer->identifier != 0) {
        uint64_t arguments[AETHER_DISPLAY_SLOTS] = {
            buffer->identifier, 0, 0, 0, 0, 0};
        struct aether_display_control control;
        aether_handle_t capability = 0;
        result =
            ask(drm, AETHER_DISPLAY_DESTROY, arguments, &control, &capability);
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        if (result == AETHER_OK)
            result = control.status;
    }
    if (buffer->address != 0)
        (void)aether_unmap(0, buffer->address, (size_t)buffer->size);
    if (buffer->memory != 0)
        (void)aether_destroy_handle(buffer->memory);
    if (buffer == &drm->scratch)
        *buffer = (struct drmdrv_buffer){0};
    else
        unpublish_buffer(drm, buffer);
    return result;
}

int drmdrv_buffer_destroy(struct drmdrv *drm, uint32_t handle) {
    struct drmdrv_buffer *buffer = drmdrv_buffer_lookup(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    if (drm->pending_flip == buffer->framebuffer)
        return AETHER_BUSY;
    if (buffer->framebuffer_references != 0) {
        buffer->handle_open = false;
        (void)uhashmap_remove(&drm->handles, handle);
        (void)uhashmap_remove(&drm->native_framebuffers, buffer->framebuffer);
        return AETHER_OK;
    }
    return discard_buffer(drm, buffer);
}

int drmdrv_framebuffer_add(struct drmdrv *drm, uint32_t handle,
                           uint32_t *framebuffer) {
    return drmdrv_framebuffer_add_view(drm, handle, 0, 0, framebuffer);
}

int drmdrv_framebuffer_add_view(struct drmdrv *drm, uint32_t handle,
                                uint32_t width, uint32_t height,
                                uint32_t *framebuffer) {
    struct drmdrv_buffer *buffer = drmdrv_buffer_lookup(drm, handle);
    if (buffer == NULL || framebuffer == NULL)
        return AETHER_NOT_FOUND;
    if ((width == 0) != (height == 0) || width > buffer->width ||
        height > buffer->height)
        return AETHER_INVALID;
    if (buffer->framebuffer_references == SIZE_MAX ||
        !uhashmap_reserve(&drm->framebuffers, drm->framebuffers.count + 1))
        return AETHER_NO_MEMORY;
    struct drmdrv_framebuffer *record = ucalloc(1, sizeof(*record));
    if (record == NULL)
        return AETHER_NO_MEMORY;
    record->id = drm->next_framebuffer++;
    record->buffer = buffer;
    record->width = width;
    record->height = height;
    record->next = drm->registered_framebuffers;
    if (record->next != NULL)
        record->next->previous = record;
    drm->registered_framebuffers = record;
    (void)uhashmap_put(&drm->framebuffers, record->id, record);
    ++buffer->framebuffer_references;
    *framebuffer = record->id;
    return AETHER_OK;
}

int drmdrv_framebuffer_remove(struct drmdrv *drm, uint32_t framebuffer) {
    struct drmdrv_framebuffer *record =
        uhashmap_get(&drm->framebuffers, framebuffer);
    if (record == NULL)
        return AETHER_NOT_FOUND;
    if (drm->pending_flip == framebuffer)
        return AETHER_BUSY;
    for (size_t index = 0; index < drm->crtc_count; ++index) {
        struct drmdrv_crtc *state = &drm->crtcs[index];
        if (state->used && state->framebuffer == framebuffer) {
            int result = drmdrv_set_crtc(drm, state->id, 0);
            if (result != AETHER_OK)
                return result;
        }
    }
    (void)uhashmap_remove(&drm->framebuffers, framebuffer);
    if (record->previous != NULL)
        record->previous->next = record->next;
    else
        drm->registered_framebuffers = record->next;
    if (record->next != NULL)
        record->next->previous = record->previous;
    struct drmdrv_buffer *buffer = record->buffer;
    ufree(record);
    --buffer->framebuffer_references;
    return buffer->framebuffer_references == 0 && !buffer->handle_open
               ? discard_buffer(drm, buffer)
               : AETHER_OK;
}

/* --- Running a command stream --------------------------------------------- */

/* The scratch buffer, made or grown to hold `length` bytes, with the client's
 * stream copied into it. */
static int scratch_fill(struct drmdrv *drm, const void *command, size_t length,
                        struct drmdrv_buffer **out) {
    struct drmdrv_buffer *scratch = &drm->scratch;
    if (!scratch->used || scratch->size < length) {
        if (scratch->used)
            (void)discard_buffer(drm, scratch);
        /* The command stream only needs linear storage. The driver reads
         * its bytes directly without allocating a texture or a render target.
         */
        int result = drmdrv_buffer_create_sized(
            drm, 1, 1, AETHER_DISPLAY_FORMAT_XRGB8888, length, scratch, NULL);
        if (result)
            return result;
        unpublish_buffer(drm, drmdrv_buffer_lookup(drm, scratch->handle));
        scratch->next = scratch->previous = NULL;
    }
    if (drm->copy_in) {
        int result =
            drm->copy_in((void *)scratch->address, (uintptr_t)command, length);
        if (result != AETHER_OK)
            return result;
    } else {
        memcpy((void *)scratch->address, command, length);
    }
    *out = scratch;
    return AETHER_OK;
}

int drmdrv_execbuffer(struct drmdrv *drm, const void *command, size_t length) {
    if (drm == NULL || drm->session == 0 || command == NULL || length == 0)
        return AETHER_INVALID;
    if (length > UINT32_MAX || (length & 3U) ||
        (drm->max_stream_bytes && length > drm->max_stream_bytes))
        return AETHER_INVALID;
    struct drmdrv_buffer *buffer = NULL;
    size_t offset = 0;
    /* A stream that already lives in one of this device's buffers is submitted
     * where it is: the service can read that memory itself, so there is nothing
     * to copy and nothing to make. */
    if (drm->copy_in || !drmdrv_buffer_containing(drm, (uintptr_t)command,
                                                  length, &buffer, &offset)) {
        int result = scratch_fill(drm, command, length, &buffer);
        if (result != AETHER_OK)
            return result;
        offset = 0;
    }
    const struct aether_display_submit settings = {.buffer = buffer->identifier,
                                                   .offset = (uint32_t)offset,
                                                   .length = (uint32_t)length,
                                                   .flags = 0};
    return drmdrv_submit(drm, &settings);
}

/* --- Modesetting ---------------------------------------------------------- */

static const struct drmdrv_buffer *
scanout_arguments(struct drmdrv *drm, uint32_t framebuffer,
                  uint64_t arguments[AETHER_DISPLAY_SLOTS]) {
    const struct drmdrv_framebuffer *record =
        uhashmap_get(&drm->framebuffers, framebuffer);
    const struct drmdrv_buffer *buffer =
        record != NULL ? record->buffer
                       : uhashmap_get(&drm->native_framebuffers, framebuffer);
    if (buffer == NULL)
        return NULL;
    arguments[0] = buffer->identifier;
    if (record != NULL) {
        arguments[1] = record->width;
        arguments[2] = record->height;
    }
    return buffer;
}

static int set_scanout(struct drmdrv *drm,
                       const uint64_t arguments[AETHER_DISPLAY_SLOTS]) {
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_SCANOUT, arguments, &control, &capability);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return result != AETHER_OK ? result : control.status;
}

int drmdrv_retire_boot_framebuffer(struct drmdrv *drm) {
    if (!drm || !drm->boot_framebuffer)
        return AETHER_INVALID;
    if (drm->pending_flip)
        return AETHER_BUSY;
    return request_status(drm, AETHER_DISPLAY_RETIRE, 0);
}

int drmdrv_set_dpms(struct drmdrv *drm, uint32_t value) {
    if (drm == NULL || drm->session == 0 || value > DRM_MODE_DPMS_OFF)
        return AETHER_INVALID;
    if (value == drm->dpms)
        return AETHER_OK;
    if (drm->pending_flip != 0)
        return AETHER_BUSY;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    if (value == DRM_MODE_DPMS_ON) {
        for (size_t index = 0; index < drm->crtc_count; ++index) {
            const struct drmdrv_crtc *state = &drm->crtcs[index];
            if (!state->used || !state->active)
                continue;
            if (!scanout_arguments(drm, state->framebuffer, arguments))
                return AETHER_NOT_FOUND;
        }
    }
    /* Virtio scanout has on/off power states. Retain the configured CRTC
     * while blanked so ON restores its framebuffer without a new modeset. */
    int result = set_scanout(drm, arguments);
    if (result == AETHER_OK)
        drm->dpms = value;
    return result;
}

int drmdrv_set_crtc(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    struct drmdrv_crtc *state = NULL;
    for (size_t index = 0; index < drm->crtc_count; ++index)
        if (drm->crtcs[index].used && drm->crtcs[index].id == crtc)
            state = &drm->crtcs[index];
    if (state == NULL)
        return AETHER_NOT_FOUND;
    /* A modeset while a flip is in the air is refused for the same reason a
     * second flip is: two requests that both end in the screen being pointed
     * somewhere are two answers about where it points, and the one that arrived
     * second is the only one that can be believed. */
    if (drm->pending_flip != 0)
        return AETHER_BUSY;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    if (framebuffer && !scanout_arguments(drm, framebuffer, arguments))
        return AETHER_NOT_FOUND;
    if (drm->dpms != DRM_MODE_DPMS_ON)
        memset(arguments, 0, sizeof(arguments));
    /* Zero is a real request here and means the screen goes dark, which is what
     * a compositor does when it is shutting down and what the protocol spells
     * as a scanout of nothing. */
    int result = set_scanout(drm, arguments);
    if (result != AETHER_OK)
        return result;
    state->framebuffer = framebuffer;
    state->x = 0;
    state->y = 0;
    state->active = framebuffer != 0;
    return AETHER_OK;
}

int drmdrv_page_flip(struct drmdrv *drm, uint32_t crtc, uint32_t framebuffer,
                     const struct drmdrv_rect *damage, uint64_t user_data) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    if (drm->dpms != DRM_MODE_DPMS_ON)
        return AETHER_INVALID;
    /* One flip at a time, which is what DRM does too: a second request while
     * one is in the air is refused with EBUSY rather than queued, because the
     * compositor is the one that knows what should be shown after this frame
     * and it has not decided yet. */
    if (drm->pending_flip != 0)
        return AETHER_BUSY;
    struct drmdrv_crtc *state = NULL;
    for (size_t index = 0; index < drm->crtc_count; ++index)
        if (drm->crtcs[index].used && drm->crtcs[index].id == crtc)
            state = &drm->crtcs[index];
    if (state == NULL)
        return AETHER_NOT_FOUND;
    if (drm->event_count == drm->event_capacity) {
        size_t capacity = drm->event_capacity ? drm->event_capacity * 2 : 8;
        if (capacity < drm->event_capacity ||
            capacity > SIZE_MAX / sizeof(*drm->events))
            return AETHER_NO_MEMORY;
        struct drmdrv_event *events = ucalloc(capacity, sizeof(*events));
        if (events == NULL)
            return AETHER_NO_MEMORY;
        if (drm->event_count != 0 && drm->event_head != 0) {
            size_t first = drm->event_capacity - drm->event_head;
            if (first > drm->event_count)
                first = drm->event_count;
            memcpy(events, drm->events + drm->event_head,
                   first * sizeof(*events));
            memcpy(events + first, drm->events,
                   (drm->event_count - first) * sizeof(*events));
        } else if (drm->event_count != 0) {
            memcpy(events, drm->events + drm->event_head,
                   drm->event_count * sizeof(*events));
        }
        ufree(drm->events);
        drm->events = events;
        drm->event_capacity = capacity;
        drm->event_head = 0;
    }
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    const struct drmdrv_buffer *buffer =
        scanout_arguments(drm, framebuffer, arguments);
    if (!buffer)
        return AETHER_NOT_FOUND;
    uint32_t operation = AETHER_DISPLAY_SCANOUT;
    if (damage && drm->staged_scanout && !buffer->resource && state->active &&
        state->framebuffer == framebuffer) {
        uint64_t width = arguments[1] ? arguments[1] : buffer->width;
        uint64_t height = arguments[2] ? arguments[2] : buffer->height;
        if (!damage->width || !damage->height || damage->x >= width ||
            damage->y >= height || damage->width > width - damage->x ||
            damage->height > height - damage->y)
            return AETHER_INVALID;
        operation = AETHER_DISPLAY_PRESENT;
        arguments[1] = damage->x;
        arguments[2] = damage->y;
        arguments[3] = damage->width;
        arguments[4] = damage->height;
    }
    int result = aether_display_request(drm->session, operation, 0, arguments);
    if (result != AETHER_OK)
        return result;
    /* Deliberately not waited for. */
    drm->pending_flip = framebuffer;
    drm->pending_crtc = crtc;
    drm->pending_user_data = user_data;
    return AETHER_OK;
}

size_t drmdrv_poll(struct drmdrv *drm) {
    if (drm == NULL || drm->session == 0)
        return 0;
    size_t before = drm->event_count;
    for (;;) {
        struct aether_display_control control;
        aether_handle_t capability = 0;
        int result = take(drm, &control, &capability, 0);
        if (result != AETHER_OK) {
            /* A closed connection has no more answers, and the flip that was
             * out will never be reported. */
            if (result == AETHER_CLOSED)
                finish_flip(drm, AETHER_CLOSED);
            return drm->event_count - before;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        if (control.operation == AETHER_DISPLAY_SCANOUT ||
            control.operation == AETHER_DISPLAY_PRESENT)
            finish_flip(drm, control.status);
    }
}

int drmdrv_wait(struct drmdrv *drm) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    if (drm->event_count)
        return AETHER_OK;
    /* Waiting on the queue and not taking from it. */
    int result = aether_queue_wait(
        drm->queue, (const struct aether_queue_header *)drm->mapping,
        AETHER_WAIT_FOREVER);
    /* A wait that ended because there was already something to read is the
     * wait succeeding, which is what the caller is about to find out. */
    return result == AETHER_BUSY ? AETHER_OK : result;
}

size_t drmdrv_event_count(struct drmdrv *drm) {
    return drm == NULL ? 0 : drm->event_count;
}

bool drmdrv_event_read(struct drmdrv *drm, struct drmdrv_event *out) {
    if (drm == NULL || drm->event_count == 0)
        return false;
    if (out != NULL)
        *out = drm->events[drm->event_head];
    drm->event_head = (drm->event_head + 1U) % drm->event_capacity;
    --drm->event_count;
    return true;
}
