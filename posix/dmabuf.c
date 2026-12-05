#include "dmabuf.h"
#include <aether/format.h>
#include "drmclient.h"
#include <aether/ambus.h>
#include <aether/device.h>
#include <aether/display.h>
#include <aether/hashmap.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* File descriptions, including descriptions queued in SCM_RIGHTS messages,
 * retain host GPU resources independently of every application's GEM handles.
 */
struct shared_display {
    uint32_t card;
    aether_handle_t queue, reply, session;
    uintptr_t mapping;
    uint64_t cookie;
    struct posix_dmabuf *buffers;
};

struct posix_dmabuf {
    struct shared_display *display;
    size_t references;
    struct posix_dmabuf *next;
    aether_handle_t memory;
    uint32_t identifier;
};

static aether_handle_t bus;
static struct ulock lock = ULOCK_INITIALIZER;
static struct uhashmap displays;

void posix_dmabuf_init(aether_handle_t endpoint) { bus = endpoint; }

static void close_display(struct shared_display *display) {
    if (display->mapping != 0) {
        const struct aether_queue_header *header = (void *)display->mapping;
        (void)aether_unmap(0, display->mapping, header->mapping_size);
    }
    /* Closing the reply queue tells the display to release its connection. */
    if (display->queue != 0)
        (void)aether_destroy_handle(display->queue);
    if (display->reply != 0)
        (void)aether_destroy_handle(display->reply);
    if (display->session != 0)
        (void)aether_destroy_handle(display->session);
    ufree(display);
}

static int exchange(struct shared_display *display, aether_handle_t channel,
                    struct aether_message *message, uint32_t operation,
                    struct aether_display_control *answer,
                    aether_handle_t *capability) {
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(2000000000);
    message->cookie = ++display->cookie;
    *capability = 0;
    int result;
    do {
        result = aether_channel_call(
            channel, message, display->queue,
            (const struct aether_queue_header *)display->mapping, deadline);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (result != AETHER_OK)
        return result;
    const struct aether_queue_header *header = (void *)display->mapping;
    for (;;) {
        struct aether_completion completion;
        aether_handle_t received = 0;
        result = aether_queue_receive(display->queue, header, &completion,
                                      &received);
        if (result == AETHER_OK) {
            if (completion.cookie != message->cookie) {
                if (received != 0)
                    (void)aether_destroy_handle(received);
                continue;
            }
            result = aether_display_decode(&completion, answer);
            if (result == AETHER_OK && answer->operation != operation)
                result = AETHER_INVALID;
            if (result == AETHER_OK)
                result = answer->status;
            if (result != AETHER_OK) {
                if (received != 0)
                    (void)aether_destroy_handle(received);
                return result;
            }
            *capability = received;
            return AETHER_OK;
        }
        if (result != AETHER_BUSY)
            return result;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;
        result = aether_queue_wait(display->queue, header, deadline);
        if (result != AETHER_OK)
            return result;
    }
}

static int open_display(uint32_t card, struct shared_display **out) {
    struct shared_display *display = uhashmap_get(&displays, card);
    if (display != NULL) {
        *out = display;
        return AETHER_OK;
    }
    if (!uhashmap_reserve(&displays, displays.count + 1))
        return AETHER_NO_MEMORY;
    display = ucalloc(1, sizeof(*display));
    if (display == NULL)
        return AETHER_NO_MEMORY;
    display->card = card;
    char name[AMBUS_NAME_SIZE];
    usnprintf(name, sizeof(name), "display/%u", card);
    int64_t endpoint = ambus_resolve(bus, name, UINT64_C(2000000000));
    int result = endpoint < 0 ? (int)endpoint : AETHER_OK;
    if (result == AETHER_OK) {
        int64_t queue = aether_queue_create(8);
        result = queue < 0 ? (int)queue : AETHER_OK;
        if (result == AETHER_OK) {
            display->queue = (aether_handle_t)queue;
            int64_t mapping = aether_queue_map(display->queue, 0, 0);
            result = mapping < 0 ? (int)mapping : AETHER_OK;
            if (result == AETHER_OK)
                display->mapping = (uintptr_t)mapping;
        }
    }
    if (result == AETHER_OK) {
        int64_t reply = aether_channel_create(display->queue);
        result = reply < 0 ? (int)reply : AETHER_OK;
        if (result == AETHER_OK)
            display->reply = (aether_handle_t)reply;
    }
    if (result == AETHER_OK) {
        struct aether_display_control control = {
            .version = AETHER_DISPLAY_VERSION,
            .operation = AETHER_DISPLAY_CONNECT,
            .flags = AETHER_DISPLAY_CONSOLE};
        struct aether_message message = {.capability = display->reply,
                                         .rights = AETHER_RIGHT_WRITE,
                                         .control_length = sizeof(control)};
        memcpy(message.control, &control, sizeof(control));
        result = exchange(display, (aether_handle_t)endpoint, &message,
                          AETHER_DISPLAY_CONNECT, &control, &display->session);
        if (result == AETHER_OK && display->session == 0)
            result = AETHER_INVALID;
    }
    if (endpoint > 0)
        (void)aether_destroy_handle((aether_handle_t)endpoint);
    if (result != AETHER_OK) {
        close_display(display);
        return result;
    }
    (void)uhashmap_put(&displays, card, display);
    *out = display;
    return AETHER_OK;
}

static int request(struct shared_display *display, uint32_t operation,
                   aether_handle_t memory, uint64_t length, uint32_t identifier,
                   struct aether_display_control *answer) {
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation = operation,
                                             .arguments = {identifier}};
    struct aether_message message = {.capability = memory,
                                     .length = length,
                                     .rights =
                                         memory != 0 ? AETHER_RIGHT_INSPECT : 0,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    aether_handle_t capability = 0;
    int result = exchange(display, display->session, &message, operation,
                          answer, &capability);
    if (capability != 0) {
        (void)aether_destroy_handle(capability);
        if (result == AETHER_OK)
            result = AETHER_INVALID;
    }
    return result;
}

int posix_dmabuf_acquire(uint32_t minor, aether_handle_t memory,
                         uint64_t length, struct posix_dmabuf **out) {
    int card = posix_drmclient_card(minor);
    if (card < 0 || memory == 0 || length == 0 || out == NULL)
        return AETHER_INVALID;
    ulock_lock(&lock);
    struct shared_display *display = NULL;
    int result = open_display((uint32_t)card, &display);
    if (result != AETHER_OK)
        goto done;
    struct posix_dmabuf *lease;
    for (lease = display->buffers; lease; lease = lease->next) {
        if (aether_memory_same(memory, lease->memory) != 1)
            continue;
        if (lease->references == SIZE_MAX) {
            result = AETHER_LIMIT;
            goto done;
        }
        ++lease->references;
        *out = lease;
        goto done;
    }
    lease = ucalloc(1, sizeof(*lease));
    if (lease == NULL) {
        result = AETHER_NO_MEMORY;
        goto done;
    }
    /* The memfd keeps its own handle. The lease retains an inspectable one
     * so independently exported descriptions can identify the same object. */
    int64_t copy = aether_duplicate_handle(memory, 0, AETHER_RIGHT_INSPECT);
    if (copy < 0) {
        result = (int)copy;
        ufree(lease);
        goto done;
    }
    struct aether_display_control answer;
    result = request(display, AETHER_DISPLAY_HOLD, memory, length, 0, &answer);
    if (result != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)copy);
        ufree(lease);
        goto done;
    }
    *lease = (struct posix_dmabuf){
        .display = display,
        .references = 1,
        .next = display->buffers,
        .memory = (aether_handle_t)copy,
        .identifier =
            (uint32_t)answer.arguments[AETHER_DISPLAY_IMPORT_SLOT_IDENTIFIER]};
    display->buffers = lease;
    *out = lease;
done:
    if (display != NULL && display->buffers == NULL) {
        (void)uhashmap_remove(&displays, display->card);
        close_display(display);
    }
    ulock_unlock(&lock);
    return result;
}

void posix_dmabuf_release(struct posix_dmabuf *lease) {
    if (lease == NULL)
        return;
    ulock_lock(&lock);
    if (--lease->references == 0) {
        struct shared_display *display = lease->display;
        struct posix_dmabuf **link = &display->buffers;
        while (*link != lease)
            link = &(*link)->next;
        *link = lease->next;
        (void)aether_destroy_handle(lease->memory);
        if (display->buffers == NULL) {
            (void)uhashmap_remove(&displays, display->card);
            close_display(display);
        } else {
            struct aether_display_control answer;
            /* A failed release remains held by the connection until its last
             * file closes. */
            (void)request(display, AETHER_DISPLAY_DESTROY, 0, 0,
                          lease->identifier, &answer);
        }
        ufree(lease);
    }
    ulock_unlock(&lock);
}
