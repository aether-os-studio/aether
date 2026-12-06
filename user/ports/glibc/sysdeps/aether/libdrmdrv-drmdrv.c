/* The Direct Rendering Manager, over the display protocol.
 *
 * Every entry point here is one round trip to the display server and, for the
 * two that make something, one message more: the buffer is made and its
 * framebuffer is the same object, so `drmdrv_buffer_create` is a single
 * request where DRM would have two. What the library adds on top is the
 * accounting -- which names have been handed out, which buffer each name
 * refers to, and which flip is still in the air -- because those are the parts
 * of DRM that live in the kernel and that a caller of DRM never gets to see
 * for itself.
 *
 * There is no lock here and no concurrency: the display protocol's client side
 * is one outstanding request at a time per connection -- the answer comes back
 * on a queue with no way to say which request it answers but the request it
 * names -- so two threads sharing one of these would take each other's
 * answers. A card node is opened per compositor and a compositor is one
 * program; a caller that wants two would open two.
 */

#include <drmdrv.h>
#include <drmioctl.h>
#include <aether/umalloc.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* Answers to the requests this file makes. Two are outstanding at once at
 * most -- a present and whatever was asked next -- so the queue is sized to
 * hold a burst rather than a backlog. */
#define REPLY_QUEUE_CAPACITY 8U

/* How long to wait for an answer before deciding the server is not coming
 * back. Long enough that a device that is merely slow is waited for, short
 * enough that a dead one is not waited on forever: the display server answers
 * out of its own main loop and can be waiting on the device itself, which is
 * where a stuck transfer would show up. */
#define REPLY_TIMEOUT_NS INT64_C(2000000000)

static struct drmdrv_buffer *buffer_of(struct drmdrv *drm, uint32_t handle) {
    return uhashmap_get(&drm->handles, handle);
}

static struct drmdrv_buffer *buffer_with_identifier(struct drmdrv *drm,
                                                    uint32_t identifier) {
    if (drm->scratch.used && drm->scratch.identifier == identifier)
        return &drm->scratch;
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

/* Gives one buffer record back to the display server. Declared here because a
 * close releases the scratch command buffer, which lives further down the file
 * than this; the definition is with the rest of the buffer machinery. */
static int discard_buffer(struct drmdrv *drm, struct drmdrv_buffer *buffer);

/* --- The reply queue ------------------------------------------------------ */

/* Takes the next answer off the queue. `deadline` is when to give up, and
 * AETHER_WAIT_FOREVER means an answer is owed and the caller will wait for it.
 *
 * An answer to a present can arrive at any time -- it is the one thing this
 * library asks for and does not wait on -- so anything that is waiting for
 * another answer has to be able to put a flip aside when it meets one. That is
 * what `fold` does, and it is why this returns whichever completion came first
 * rather than the one the caller hoped for. */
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
            if (result == AETHER_BUSY || result == AETHER_TIMED_OUT)
                return result;
            continue;
        }
        if (result != AETHER_OK)
            return result;
        return aether_display_decode(&completion, control);
    }
}

/* A flip the device has finished. The event says which buffer is on the
 * screen now, which is what the compositor asked to be told; the sequence
 * counts the flips this device has completed, the way a vertical blank count
 * would if there were one to count. */
static void finish_flip(struct drmdrv *drm, bool presented) {
    if (drm->pending_flip == 0)
        return;
    if (presented) {
        for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index) {
            struct drmdrv_crtc *state = &drm->crtcs[index];
            if (state->used && state->id == drm->pending_crtc) {
                state->framebuffer = drm->pending_flip;
                state->active = true;
                break;
            }
        }
    }
    if (drm->event_count == DRMDRV_EVENT_LIMIT) {
        /* The reader has stopped reading. Dropping the oldest keeps the most
         * recent truth and costs a compositor nothing it was still using: a
         * flip event is only good until the next one, and the frames it
         * describes have already been shown. */
        drm->event_head = (drm->event_head + 1U) % DRMDRV_EVENT_LIMIT;
        --drm->event_count;
    }
    unsigned int index =
        (drm->event_head + drm->event_count) % DRMDRV_EVENT_LIMIT;
    struct drmdrv_event *event = &drm->events[index];
    event->type = 2U; /* DRM_EVENT_FLIP_COMPLETE */
    event->user_data = drm->pending_user_data;
    event->sequence = drm->flip_sequence++;
    event->crtc = drm->pending_crtc;
    /* When the frame reached the screen. This is the moment to read a clock
     * in: the device has answered that it is scanning this buffer out, and a
     * compositor reporting a presentation time to a client is reporting *this*
     * one -- the time the frame was shown, not the time the program asked.
     *
     * The clock is the machine's monotonic one, which is what the card says it
     * is: `DRM_CAP_TIMESTAMP_MONOTONIC` is answered true, and this is the
     * field that makes it true. A clock that could not be read leaves the
     * stamp at zero rather than inventing one, which is what a device with no
     * idea what time it is would report and is not a time any viewer would
     * mistake for a real one. */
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

/* Waits for the answer to the request named by `operation`.
 *
 * A flip that finished while this was waiting is folded into the event queue
 * and waited past. That is not a rare case: a flip is the one request this
 * library sends without waiting for it, so its answer can arrive in the middle
 * of any later request's wait -- and an answer taken for the wrong request is
 * a flip reported as a modeset. */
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
            if (control->operation == AETHER_DISPLAY_SCANOUT)
                finish_flip(drm, control->status == AETHER_OK);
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
    return await(drm, operation, control, capability);
}

/* The same, with a memory object travelling beside the numbers. There is no
 * reply capability to report, so the caller's is not asked for: the one
 * operation that comes through here -- `AETHER_DISPLAY_IMPORT` -- answers with
 * numbers about a buffer the server already had. */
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
}

int drmdrv_open(struct drmdrv *drm, aether_handle_t endpoint, uint64_t cookie) {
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
    int result = aether_display_connect(endpoint, (aether_handle_t)channel,
                                        AETHER_DISPLAY_MASTER, cookie);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)channel);
        drmdrv_close(drm);
        return result;
    }
    /* The connection itself is what is being waited for, so the wait goes to
     * the endpoint: until the answer arrives there is no session to ask
     * about. */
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
     * and the CRTC exists whether or not anything is on it -- a compositor
     * asks what is there before it decides what to show. */
    drm->crtcs[0].used = true;
    drm->crtcs[0].id = DRMDRV_CRTC_ID;
    drm->next_handle = 1;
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
    if (drm->session != 0)
        (void)aether_destroy_handle(drm->session);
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
     * host resizes it whenever it likes. A compositor that kept the size from
     * the open would draw at a size the device stopped scanning out. */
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

int drmdrv_capset(struct drmdrv *drm, struct drmdrv_renderer *info, void *blob,
                  size_t length, size_t *written) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    if (written != NULL)
        *written = 0;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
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
     * however long the device said. The count in the answer is therefore the
     * description and not the mapping, which is the number the caller is
     * asking about and the one a caller copying it out has to be bounded by. */
    struct drmdrv_renderer found = {.version = (uint32_t)control.arguments[0],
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
        memcpy(blob, (const void *)(uintptr_t)address, copying);
        (void)aether_unmap(0, (uint64_t)address, mapped);
    }
    (void)aether_destroy_handle(capability);
    return AETHER_OK;
}

/* What the device is, asked once and kept.
 *
 * The answer is a memory object rather than fields in the reply, for the reason
 * the capset's is: it is a fixed-layout text with three strings in it, and the
 * strings are what does not fit six slots. What a reader does with one is map
 * it, copy it and let it go.
 *
 * Nothing here decides whether the answer is *right* -- this library has no way
 * to know what its device is called -- but it does decide whether the answer is
 * well formed: a reply that carried no memory, or one whose length is not the
 * structure's, is refused rather than read, because reading a shorter one would
 * be reading whatever the server's allocator had left in the rest of it. */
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
     * request with more than six numbers travels: the two are the same size
     * and the assertion beside the struct is what keeps that so. */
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
     * names are the same memory and a caller may come back holding either.
     * The field holds the server's name for it -- that is what travelled --
     * so the record is found by that and not by the handle. */
    struct drmdrv_buffer *buffer =
        buffer_with_identifier(drm, settings->buffer);
    if (buffer != NULL) {
        if (buffer != &drm->scratch) {
            if (buffer->resource != 0)
                (void)uhashmap_remove(&drm->resources, buffer->resource);
            (void)uhashmap_put(&drm->resources, made, buffer);
        }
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
    /* Nothing comes back but the status. A transfer is a copy with no answer
     * to it -- what the caller learns from it is that the memory is now a
     * certain way round, and that is learned by looking at the memory. */
    return control.status;
}

int drmdrv_submit(struct drmdrv *drm,
                  const struct aether_display_submit *settings) {
    if (drm == NULL || drm->session == 0 || settings == NULL)
        return AETHER_INVALID;
    /* Copied into the slots the same way a resource and a transfer are: the
     * four numbers fit as numbers, but the request is the operation's and the
     * struct is the shape both ends read it by. */
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    memcpy(arguments, settings, sizeof(*settings));
    struct aether_display_control control;
    aether_handle_t capability = 0;
    int result =
        ask(drm, AETHER_DISPLAY_SUBMIT, arguments, &control, &capability);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result != AETHER_OK)
        return result;
    /* The status and nothing else, for the same reason a transfer answers with
     * only that: what a submit learns from the device is whether the stream
     * ran, and that is what the status is. There is nothing to hand back --
     * everything a stream produces is in the resources it wrote. */
    return control.status;
}

int drmdrv_map(struct drmdrv *drm, uint32_t handle, uint64_t *offset) {
    if (drm == NULL || offset == NULL)
        return AETHER_INVALID;
    struct drmdrv_buffer *buffer = buffer_of(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    /* The address the buffer's memory is already at. There is nothing to map
     * and nothing to choose: a second window onto memory this program already
     * has would be a second thing to keep in step with the first, which is what
     * `drmdrv_card_map` says at length. */
    *offset = buffer->address;
    return AETHER_OK;
}

/* --- Buffers -------------------------------------------------------------- */

/* Tell the display server that a buffer it has just made is not going to be
 * kept, and give up what came with it.
 *
 * The one caller is a table here that had no room for the record. The row the
 * server made is the server's until it is told otherwise, and a client that
 * could not record it is a client that will never destroy it: what is left is a
 * row in a table the server never clears and never exits out of, and a row is a
 * whole screenful of the memory the machine shares with the device. Telling the
 * server now is the only thing that gives it back. */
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
     * compositor has to put in the first three. Which of the two it is is
     * asked of the format rather than assumed from the one format there used
     * to be, since the orders with the red channel at the low end have an
     * alpha byte in them as much as the ones with it at the high end. */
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
     * fourth is either ignored or alpha. An imported buffer's format is the
     * maker's and is not carried here -- what a reader wants of these two is
     * whether there is an alpha channel, and the memory is four bytes a pixel
     * whichever of them it is. */
    buffer->bits = 32;
    buffer->depth = 32;
    publish_buffer(drm, buffer);
    if (out != NULL)
        *out = *buffer;
    return AETHER_OK;
}

void *drmdrv_buffer_pixels(struct drmdrv *drm, uint32_t handle) {
    struct drmdrv_buffer *buffer = buffer_of(drm, handle);
    return buffer != NULL ? (void *)buffer->address : NULL;
}

int drmdrv_buffer_memory(struct drmdrv *drm, uint32_t handle,
                         aether_handle_t *memory, uint64_t *size) {
    struct drmdrv_buffer *buffer = buffer_of(drm, handle);
    if (buffer == NULL)
        return AETHER_NOT_FOUND;
    if (memory != NULL)
        *memory = buffer->memory;
    if (size != NULL)
        *size = buffer->size;
    return AETHER_OK;
}

/* Whether an address is a buffer's, and whether there is room there for what
 * the caller asked to map.
 *
 * The size is checked and not ignored, because the address being right is not
 * the whole of what a mapping claims: a caller that mapped the first page of a
 * buffer and then wrote a screenful through it would be writing past the end of
 * the memory that was handed over, and finding that out then is worse than
 * being told now. */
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
 * with, and the mapping and the capability the client holds go with it.
 *
 * This is the record-level half of `drmdrv_buffer_destroy`, which is why it
 * takes the record and not a handle. The scratch command buffer is a record the
 * table does not hold -- it is the library's own and no caller can name it --
 * and it is released through here rather than through the public call, which
 * would look for it by a handle it was never given. */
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
    struct drmdrv_buffer *buffer = buffer_of(drm, handle);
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
    struct drmdrv_buffer *buffer = buffer_of(drm, handle);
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
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index) {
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

/* How wide the scratch command buffer is made. It is a texture because that is
 * the only memory this device makes, and the stream is a byte range inside it:
 * the row is this many texels of four bytes, and a stream longer than one row
 * is carried by more rows rather than a wider one. `scratch_fill` grows the
 * height to fit, so this width is a choice about shape and not a bound on the
 * stream -- four kilobytes a row keeps the resource a shape no device has to
 * be asked about (a width of a directory's worth of texels would be), and the
 * height that follows is as many rows as the stream needs. */
#define DRMDRV_SCRATCH_WIDTH 1024U

/* The scratch buffer, made or grown to hold `length` bytes, with the client's
 * stream copied into it.
 *
 * A renderer builds its stream in memory of its own and the display service can
 * only read one out of a buffer it made, so the bytes are copied here -- into
 * memory both ends already hold -- and the submit that follows names this
 * buffer. The copy is the price of a stream that lives outside the device's
 * buffers, and it is paid once per submission; a renderer that built its stream
 * in one of its own buffers would not pay it and would be submitted in place.
 *
 * The buffer is made with a 3D resource of its own, because a submit is against
 * a buffer's resource and the service refuses one that has none. The resource's
 * shape does not matter to the stream -- the stream is bytes, read out of the
 * memory, not sampled as a picture -- so it is the smallest shape that holds
 * the bytes, in the one target and bind the rest of this driver already proves
 * the device takes. */
static int scratch_fill(struct drmdrv *drm, const void *command, size_t length,
                        struct drmdrv_buffer **out) {
    struct drmdrv_buffer *scratch = &drm->scratch;
    if (!scratch->used || scratch->size < length) {
        if (scratch->used)
            (void)discard_buffer(drm, scratch);
        uint32_t height = (uint32_t)((length + DRMDRV_SCRATCH_WIDTH * 4U - 1U) /
                                     (DRMDRV_SCRATCH_WIDTH * 4U));
        if (height == 0)
            height = 1;
        int result =
            drmdrv_buffer_create(drm, DRMDRV_SCRATCH_WIDTH, height,
                                 AETHER_DISPLAY_FORMAT_XRGB8888, scratch, NULL);
        if (result != AETHER_OK)
            return result;
        struct drmdrv_buffer *record = buffer_of(drm, scratch->handle);
        unpublish_buffer(drm, record);
        scratch->next = NULL;
        scratch->previous = NULL;
        struct aether_display_resource settings = {
            .buffer = scratch->identifier,
            .target = VIRGL_TARGET_2D,
            .format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
            /* The bind a texture is made with rather than the one a vertex
             * buffer is, because the stream is read out of this memory by the
             * display service and never sampled by the renderer -- so the bind
             * says nothing that matters here, and this is the pair the rest of
             * the driver already makes resources with and the device is known
             * to accept. `VIRGL_BIND_VERTEX_BUFFER` would be the honest word
             * for what the bytes are, and it is the one shape no device has yet
             * been asked to take, which is the wrong thing for a resource whose
             * only job is to exist. */
            .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
            .width = DRMDRV_SCRATCH_WIDTH,
            .height = height,
            .depth = 1,
            .array_size = 1,
            .last_level = 0,
            .nr_samples = 0,
            .flags = 0};
        uint32_t resource = 0;
        result = drmdrv_resource(drm, &settings, &resource);
        if (result != AETHER_OK) {
            (void)discard_buffer(drm, scratch);
            return result;
        }
        /* Recorded here because the resource call's own bookkeeping looks the
         * buffer up in the table, and this one is not in it -- see the note on
         * the field. A submit does not read it; keeping it is what makes the
         * record say what was made of it. */
        scratch->resource = resource;
    }
    memcpy((void *)scratch->address, command, length);
    *out = scratch;
    return AETHER_OK;
}

int drmdrv_execbuffer(struct drmdrv *drm, const void *command, size_t length) {
    if (drm == NULL || drm->session == 0 || command == NULL || length == 0)
        return AETHER_INVALID;
    struct drmdrv_buffer *buffer = NULL;
    size_t offset = 0;
    /* A stream that already lives in one of this device's buffers is submitted
     * where it is: the service can read that memory itself, so there is nothing
     * to copy and nothing to make. This is the path a renderer takes when it
     * built its stream in a buffer it owns -- and it is the whole of what
     * `drmdrv_buffer_containing` is for. */
    if (!drmdrv_buffer_containing(drm, (uintptr_t)command, length, &buffer,
                                  &offset)) {
        int result = scratch_fill(drm, command, length, &buffer);
        if (result != AETHER_OK)
            return result;
        offset = 0;
    }
    const struct aether_display_submit settings = {.buffer = buffer->identifier,
                                                   .offset = (uint32_t)offset,
                                                   .length = (uint32_t)length,
                                                   .reserved = 0};
    return drmdrv_submit(drm, &settings);
}

/* --- Modesetting ---------------------------------------------------------- */

static bool scanout_arguments(struct drmdrv *drm, uint32_t framebuffer,
                              uint64_t arguments[AETHER_DISPLAY_SLOTS]) {
    if (framebuffer == 0)
        return true;
    const struct drmdrv_framebuffer *record =
        uhashmap_get(&drm->framebuffers, framebuffer);
    const struct drmdrv_buffer *buffer =
        record != NULL ? record->buffer
                       : uhashmap_get(&drm->native_framebuffers, framebuffer);
    if (buffer == NULL)
        return false;
    arguments[0] = buffer->identifier;
    if (record != NULL) {
        arguments[1] = record->width;
        arguments[2] = record->height;
    }
    return true;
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

int drmdrv_set_dpms(struct drmdrv *drm, uint32_t value) {
    if (drm == NULL || drm->session == 0 || value > DRM_MODE_DPMS_OFF)
        return AETHER_INVALID;
    if (value == drm->dpms)
        return AETHER_OK;
    if (drm->pending_flip != 0)
        return AETHER_BUSY;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    if (value == DRM_MODE_DPMS_ON) {
        for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index) {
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
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index)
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
    if (!scanout_arguments(drm, framebuffer, arguments))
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
                     uint64_t user_data) {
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
    for (unsigned int index = 0; index < DRMDRV_CRTC_LIMIT; ++index)
        if (drm->crtcs[index].used && drm->crtcs[index].id == crtc)
            state = &drm->crtcs[index];
    if (state == NULL)
        return AETHER_NOT_FOUND;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    if (framebuffer == 0 || !scanout_arguments(drm, framebuffer, arguments))
        return AETHER_NOT_FOUND;
    int result = aether_display_request(drm->session, AETHER_DISPLAY_SCANOUT, 0,
                                        arguments);
    if (result != AETHER_OK)
        return result;
    /* Deliberately not waited for. The answer is this flip completing, and
     * waiting for it here would make a flip a synchronous operation -- the
     * compositor would draw a frame, block until it was on the screen, and
     * only then start the next one, which is the shape of a program that
     * cannot overlap anything with anything. */
    drm->pending_flip = framebuffer;
    drm->pending_crtc = crtc;
    drm->pending_user_data = user_data;
    return AETHER_OK;
}

unsigned int drmdrv_poll(struct drmdrv *drm) {
    if (drm == NULL || drm->session == 0)
        return 0;
    unsigned int before = drm->event_count;
    for (;;) {
        struct aether_display_control control;
        aether_handle_t capability = 0;
        int result = take(drm, &control, &capability, 0);
        if (result != AETHER_OK) {
            /* A closed connection has no more answers, and the flip that was
             * out will never be reported. Finishing it now is the honest
             * reading: whatever the device did with the frame, the compositor
             * is not going to be told about it, and a compositor waiting for
             * an event that cannot come has stopped drawing. */
            if (result == AETHER_CLOSED)
                finish_flip(drm, false);
            return drm->event_count - before;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        if (control.operation == AETHER_DISPLAY_SCANOUT)
            finish_flip(drm, control.status == AETHER_OK);
    }
}

int drmdrv_wait(struct drmdrv *drm) {
    if (drm == NULL || drm->session == 0)
        return AETHER_INVALID;
    /* Waiting on the queue and not taking from it. What is being waited for is
     * the device's answer, and which answer it is is not known until it is
     * read -- so the reading stays in the one place that folds a flip aside
     * when the caller was waiting for something else. */
    int result = aether_queue_wait(
        drm->queue, (const struct aether_queue_header *)drm->mapping,
        AETHER_WAIT_FOREVER);
    /* A wait that ended because there was already something to read is the
     * wait succeeding, which is what the caller is about to find out. */
    return result == AETHER_BUSY ? AETHER_OK : result;
}

unsigned int drmdrv_event_count(struct drmdrv *drm) {
    return drm == NULL ? 0 : drm->event_count;
}

bool drmdrv_event_read(struct drmdrv *drm, struct drmdrv_event *out) {
    if (drm == NULL || drm->event_count == 0)
        return false;
    if (out != NULL)
        *out = drm->events[drm->event_head];
    drm->event_head = (drm->event_head + 1U) % DRMDRV_EVENT_LIMIT;
    --drm->event_count;
    return true;
}
