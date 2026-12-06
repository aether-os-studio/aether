/* The client end of `aether/cdev.h`, so a driver behind a device node is
   reached directly rather than through posix. See `aether-cdev.h`. */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/cdev.h>
#include <aether/exec.h>
#include <aether/hashmap.h>
#include <aether/lock.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#include "aether-cdev.h"
#include "aether-libc.h"
#include "aether-poll.h"
#include "aether-posix.h"
#include "aether-window.h"
#include "event-local.h"

#define REPLY_QUEUE 8U
#define LOOKUP_NS UINT64_C(200000000)
#define CLOSE_NS UINT64_C(5000000000)
#define LIVENESS_NS UINT64_C(1000000000)
/* How long a major nothing serves is not asked about again. */
#define ABSENT_NS UINT64_C(1000000000)

struct session {
    uint32_t major, minor;
    size_t references;
    struct ulock lock;
    aether_handle_t queue, reply, channel, answer_channel;
    const struct aether_queue_header *mapping;
    aether_handle_t window_memory, status_memory;
    uint8_t *window;
    struct aether_cdev_status *status;
    uint64_t owner, object, file, token, cookie, features;
    bool logged_transport_error;
};

struct endpoint {
    aether_handle_t channel;
    uint64_t owner;
    uint64_t absent_until;
};

static struct ulock table_lock = ULOCK_INITIALIZER;
static struct uhashmap sessions;
static struct uhashmap endpoints;

static uint64_t now(void) {
    int64_t clock = aether_clock(AETHER_CLOCK_MONOTONIC);
    return clock < 0 ? 0 : (uint64_t)clock;
}

static aether_handle_t bus(void) {
    const struct aether_bootstrap *bootstrap =
        (const struct aether_bootstrap *)(uintptr_t)getauxval(
            AETHER_AT_BOOTSTRAP);
    return bootstrap != NULL ? bootstrap->endpoint : 0;
}

static int cdev_errno(int status) {
    switch (status) {
    case AETHER_NOT_FOUND:
        return ENXIO;
    case AETHER_NOT_SUPPORTED:
        return ENODEV;
    case AETHER_CLOSED:
        return EIO;
    default:
        return __aether_errno(status);
    }
}

/* Majors posix answers itself; nothing on the bus is asked about them. */
static bool served_by_posix(uint32_t major) {
    switch (major) {
    case AETHER_MAJOR_MEMORY:
    case AETHER_MAJOR_VT:
    case AETHER_MAJOR_TTY:
    case AETHER_MAJOR_BLOCK:
    case AETHER_MAJOR_INPUT:
    case AETHER_MAJOR_PTS:
    case AETHER_MAJOR_PTMX:
        return true;
    default:
        return false;
    }
}

static char *append_number(char *name, uint64_t number) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + number % 10U);
        number /= 10U;
    } while (number != 0);
    while (count != 0)
        *name++ = digits[--count];
    *name = 0;
    return name;
}

/* The loader uses this file as well. Keep diagnostics independent of stdio. */
static char *log_field(char *out, const char *label, uint64_t number) {
    size_t length = strlen(label);
    memcpy(out, label, length);
    return append_number(out + length, number);
}

static void log_transport_error(struct session *session, const char *stage,
                                uint32_t operation, uint64_t request,
                                int status) {
    if (session->major != AETHER_MAJOR_DRM || session->logged_transport_error ||
        status == AETHER_BUSY || operation == AETHER_CDEV_CLOSE)
        return;
    session->logged_transport_error = true;
    char message[192];
    char *end = log_field(message, "DRM cdev minor=", session->minor);
    end = log_field(end, " file=", session->file);
    end = log_field(end, " cookie=", session->cookie);
    end = log_field(end, stage, operation);
    end = log_field(end, " request=", request);
    end = log_field(end, " status=-", (uint64_t)-(int64_t)status);
    (void)aether_log_print(AETHER_LOG_WARN, message, (size_t)(end - message));
}

struct reply_ends {
    aether_handle_t queue, channel;
    const struct aether_queue_header *mapping;
};

static int ends_open(struct reply_ends *ends) {
    int64_t handle = aether_queue_create(REPLY_QUEUE);
    if (handle < 0)
        return (int)handle;
    ends->queue = (aether_handle_t)handle;
    handle = aether_queue_map(ends->queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    ends->mapping = (const struct aether_queue_header *)(uintptr_t)handle;
    handle = aether_channel_create(ends->queue);
    if (handle < 0)
        return (int)handle;
    ends->channel = (aether_handle_t)handle;
    return AETHER_OK;
}

static void ends_close(struct reply_ends *ends) {
    if (ends->channel != 0)
        (void)aether_destroy_handle(ends->channel);
    if (ends->mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)ends->mapping,
                           ends->mapping->mapping_size);
    if (ends->queue != 0)
        (void)aether_destroy_handle(ends->queue);
    *ends = (struct reply_ends){0};
}

/* One question to the bus, without waiting for the name to appear. */
static int64_t lookup_once(uint32_t major, const char *name, uint64_t *owner) {
    aether_handle_t endpoint = bus();
    if (endpoint == 0)
        return AETHER_NOT_FOUND;
    struct reply_ends ends = {0};
    int64_t result = ends_open(&ends);
    if (result == AETHER_OK)
        result = ambus_lookup_owner(endpoint, ends.channel, name, major);
    uint64_t deadline = now() + LOOKUP_NS;
    while (result == AETHER_OK) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int received = aether_queue_receive(ends.queue, ends.mapping,
                                            &completion, &capability);
        if (received == AETHER_BUSY) {
            if (now() >= deadline) {
                result = AETHER_TIMED_OUT;
                break;
            }
            (void)aether_queue_wait(ends.queue, ends.mapping, deadline);
            continue;
        }
        if (received != AETHER_OK) {
            result = received;
            break;
        }
        struct ambus_control control;
        if (ambus_decode(&completion, &control) != AETHER_OK ||
            control.operation != AMBUS_LOOKUP_OWNER ||
            completion.cookie != major) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (control.status == AETHER_OK && capability != 0) {
            memcpy(owner, control.name, sizeof(*owner));
            if (*owner != 0) {
                result = (int64_t)capability;
                break;
            }
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        result = control.status != AETHER_OK ? control.status : AETHER_INVALID;
    }
    ends_close(&ends);
    return result;
}

/* The provider of a major, cached; called with the table lock held. */
static int cached_endpoint(uint32_t major, uint64_t key, const char *name,
                           struct endpoint **provider) {
    struct endpoint *known = uhashmap_get(&endpoints, key);
    if (known != NULL && known->channel != 0 &&
        aether_channel_status(known->channel) != AETHER_OK) {
        (void)aether_destroy_handle(known->channel);
        known->channel = 0;
    }
    if (known != NULL && known->channel != 0) {
        *provider = known;
        return AETHER_OK;
    }
    if (known != NULL && now() < known->absent_until)
        return AETHER_NOT_FOUND;
    if (known == NULL) {
        known = ucalloc(1, sizeof(*known));
        if (known == NULL || !uhashmap_put(&endpoints, key, known)) {
            ufree(known);
            return AETHER_NO_MEMORY;
        }
    }
    int64_t found = lookup_once(major, name, &known->owner);
    if (found < 0) {
        known->absent_until = now() + ABSENT_NS;
        return AETHER_NOT_FOUND;
    }
    known->channel = (aether_handle_t)found;
    *provider = known;
    return AETHER_OK;
}

static uint32_t drm_card_number(uint32_t minor) {
    return minor >= AETHER_DRM_RENDER_BASE ? minor - AETHER_DRM_RENDER_BASE
                                           : minor;
}

static int endpoint_for(uint32_t major, uint32_t minor,
                        struct endpoint **provider) {
    char name[AMBUS_NAME_SIZE] = AETHER_CDEV_PREFIX;
    char *end = append_number(name + sizeof(AETHER_CDEV_PREFIX) - 1, major);
    if (major == AETHER_MAJOR_DRM) {
        uint32_t card = drm_card_number(minor);
        *end = '/';
        append_number(end + 1, card);
        uint64_t key = (uint64_t)major << 32 | card;
        int result = cached_endpoint(major, key, name, provider);
        if (result != AETHER_NOT_FOUND)
            return result;
    }
    *end = 0;
    return cached_endpoint(major, major, name, provider);
}

static void session_free(struct session *session) {
    if (session->status != NULL)
        (void)aether_unmap(0, (uintptr_t)session->status, AETHER_PAGE_SIZE);
    if (session->window != NULL)
        (void)aether_unmap(0, (uintptr_t)session->window,
                           AETHER_CDEV_WINDOW_SIZE);
    struct reply_ends ends = {session->queue, session->reply, session->mapping};
    if (session->reply != 0)
        (void)aether_channel_close(session->reply);
    aether_handle_t handles[] = {session->status_memory, session->window_memory,
                                 session->channel, session->answer_channel};
    for (size_t index = 0; index < sizeof(handles) / sizeof(*handles); ++index)
        if (handles[index] != 0)
            (void)aether_destroy_handle(handles[index]);
    ends_close(&ends);
    ufree(session);
}

/* The next message for this session; a blocked driver is waited on for as
   long as it stays alive. */
static int receive(struct session *session, uint64_t deadline,
                   struct aether_completion *completion,
                   struct aether_cdev_control *control,
                   aether_handle_t *capability) {
    for (;;) {
        *capability = 0;
        int result = aether_queue_receive(session->queue, session->mapping,
                                          completion, capability);
        if (result == AETHER_BUSY) {
            if (aether_channel_status(session->channel) != AETHER_OK)
                return AETHER_CLOSED;
            uint64_t moment = now();
            if (deadline != 0 && moment >= deadline)
                return AETHER_TIMED_OUT;
            uint64_t wake = moment + LIVENESS_NS;
            if (deadline != 0 && deadline < wake)
                wake = deadline;
            (void)aether_queue_wait(session->queue, session->mapping, wake);
            continue;
        }
        if (result != AETHER_OK)
            return result;
        if (completion->sender_program == session->owner &&
            aether_cdev_decode(completion, control) == AETHER_OK) {
            if (completion->cookie == 0 &&
                control->operation == AETHER_CDEV_CLOSE && *capability == 0)
                return AETHER_CLOSED;
            return AETHER_OK;
        }
        if (*capability != 0) {
            (void)aether_destroy_handle(*capability);
            *capability = 0;
        }
        if (deadline != 0 && now() >= deadline)
            return AETHER_TIMED_OUT;
    }
}

static int answer(struct session *session, uint64_t cookie, int32_t status,
                  aether_handle_t capability, uint64_t length,
                  const uint64_t arguments[AETHER_CDEV_SLOTS]) {
    return aether_cdev_send(session->answer_channel, AETHER_CDEV_ANSWER, status,
                            capability, length, cookie, arguments);
}

static bool window_range(uint64_t offset, uint64_t length) {
    return offset <= AETHER_CDEV_WINDOW_SIZE &&
           length <= AETHER_CDEV_WINDOW_SIZE - offset;
}

static struct session *session_of(int descriptor) {
    return descriptor >= 0 ? uhashmap_get(&sessions, (uint64_t)descriptor)
                           : NULL;
}

/* Install memory as a dma-buf descriptor, the way a card exports a buffer. */
static int export_memory(aether_handle_t memory, uint64_t size, uint32_t flags,
                         uint64_t kind, uint32_t minor, int *descriptor) {
    if (kind != AETHER_CDEV_EXPORT_DMABUF && kind != AETHER_CDEV_EXPORT_SYNC)
        return EINVAL;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MEMFD_ADOPT,
        .arguments = {
            kind == AETHER_CDEV_EXPORT_SYNC
                ? AETHER_POSIX_MFD_SYNC | AETHER_POSIX_MFD_CLOEXEC
                : AETHER_POSIX_MFD_DMABUF |
                      ((flags & O_RDWR) ? 0U : AETHER_POSIX_MFD_DMABUF_RDONLY) |
                      ((flags & O_CLOEXEC) != 0 ? AETHER_POSIX_MFD_CLOEXEC : 0),
            minor}};
    int error = __aether_posix_request(&control, memory, size, NULL, NULL);
    if (error != 0)
        return error;
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return EPROTO;
    *descriptor = (int)control.arguments[0];
    return 0;
}

/* A driver reaching back while a request is out. */
static void serve_callback(struct session *session,
                           const struct aether_completion *completion,
                           const struct aether_cdev_control *control,
                           aether_handle_t capability) {
    uint64_t arguments[AETHER_CDEV_SLOTS] = {0};
    const uint64_t *in = control->arguments;
    int32_t status = AETHER_OK;
    aether_handle_t send = 0;
    uint64_t length = 0;
    switch (control->operation) {
    case AETHER_CDEV_COPY_IN:
    case AETHER_CDEV_COPY_OUT: {
        uint64_t address = in[AETHER_CDEV_COPY_ADDRESS];
        uint64_t size = in[AETHER_CDEV_COPY_LENGTH];
        uint64_t offset = in[AETHER_CDEV_COPY_WINDOW];
        if (!window_range(offset, size) || (address == 0 && size != 0)) {
            status = AETHER_FAULT;
            break;
        }
        if (control->operation == AETHER_CDEV_COPY_IN)
            memcpy(session->window + offset, (const void *)(uintptr_t)address,
                   (size_t)size);
        else
            memcpy((void *)(uintptr_t)address, session->window + offset,
                   (size_t)size);
        break;
    }
    case AETHER_CDEV_FILE: {
        ulock_lock(&table_lock);
        if (in[AETHER_CDEV_FILE_NEXT]) {
            uint64_t next = AETHER_POSIX_FD_LIMIT;
            for (size_t i = 0; i < sessions.capacity; i++) {
                const struct uhashmap_entry *entry = &sessions.entries[i];
                if (entry->value && entry->key >= in[AETHER_CDEV_FILE_FD] &&
                    entry->key < next)
                    next = entry->key;
            }
            arguments[AETHER_CDEV_FILE_NEXT] = 1;
            arguments[AETHER_CDEV_FILE_FD] = next;
            ulock_unlock(&table_lock);
            break;
        }
        struct session *other = session_of((int)in[AETHER_CDEV_FILE_FD]);
        uint64_t major = in[AETHER_CDEV_FILE_MAJOR] != 0
                             ? in[AETHER_CDEV_FILE_MAJOR]
                             : session->major;
        if (other != NULL && other->major == major) {
            arguments[0] = other->file;
            arguments[1] = other->token;
            arguments[AETHER_CDEV_FILE_MINOR] = other->minor;
        } else {
            status = AETHER_NOT_FOUND;
        }
        ulock_unlock(&table_lock);
        break;
    }
    case AETHER_CDEV_FD_MEMORY: {
        if (in[1] == AETHER_CDEV_MEMORY_EVENTFD) {
            if (in[0] > INT_MAX) {
                status = AETHER_BAD_HANDLE;
                break;
            }
            status = __aether_eventfd_memory((int)in[0], &send);
            if (status == AETHER_BAD_HANDLE) {
                int saved = errno;
                if (__fcntl64((int)in[0], F_GETFD) >= 0)
                    status = AETHER_WRONG_TYPE;
                __set_errno(saved);
            }
            if (status == AETHER_OK) {
                arguments[0] = length = AETHER_PAGE_SIZE;
                arguments[1] = AETHER_CDEV_RDWR;
                arguments[2] = AETHER_CDEV_MEMORY_EVENTFD;
            }
            break;
        }
        if (in[1] == AETHER_CDEV_EXPORT_SYNC) {
            struct aether_posix_control query = {
                .version = AETHER_POSIX_VERSION,
                .operation = AETHER_POSIX_MEMFD,
                .arguments = {in[0], AETHER_POSIX_SYNC_MEMORY}};
            if (__aether_posix_request(&query, 0, 0, NULL, &send) || !send) {
                status = AETHER_BAD_HANDLE;
                break;
            }
            arguments[0] = length = query.arguments[0];
            arguments[2] = AETHER_CDEV_EXPORT_SYNC;
            break;
        }
        uint64_t used = 0, capacity = 0;
        uint32_t access;
        int error = __aether_file_memory((int)in[0], 0, &send, &used, &capacity,
                                         &access);
        if (error != 0 || capacity == 0) {
            status = AETHER_INVALID;
            break;
        }
        arguments[0] = used != 0 ? used : capacity;
        arguments[1] = (access & AETHER_PROT_WRITE) ? AETHER_CDEV_RDWR : 0;
        length = capacity;
        break;
    }
    case AETHER_CDEV_FD_EXPORT: {
        int descriptor = -1;
        if (capability == 0 || completion->length == 0 ||
            export_memory(capability, completion->length, (uint32_t)in[1],
                          in[2], session->minor, &descriptor) != 0) {
            status = AETHER_INVALID;
            break;
        }
        arguments[0] = (uint64_t)descriptor;
        break;
    }
    default:
        status = AETHER_NOT_SUPPORTED;
        break;
    }
    (void)answer(session, completion->cookie, status, send, length, arguments);
    if (send != 0)
        (void)aether_destroy_handle(send);
}

static int send_request(aether_handle_t channel, uint32_t operation,
                        aether_handle_t capability, uint64_t length,
                        uint64_t cookie, const uint64_t *arguments,
                        uint64_t deadline) {
    int result;
    do {
        result = aether_cdev_send(channel, operation, AETHER_OK, capability,
                                  length, cookie, arguments);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY && (deadline == 0 || now() < deadline));
    return result;
}

/* Send one request and run callbacks until its reply; the session lock is
   held by the caller. */
static int transact(struct session *session, uint32_t operation,
                    const uint64_t arguments[AETHER_CDEV_SLOTS],
                    aether_handle_t capability, uint64_t length,
                    uint64_t deadline, struct aether_cdev_control *reply,
                    struct aether_completion *completion,
                    aether_handle_t *received) {
    uint64_t cookie = ++session->cookie;
    int result = send_request(session->channel, operation, capability, length,
                              cookie, arguments, deadline);
    uint64_t request = operation == AETHER_CDEV_IOCTL
                           ? arguments[AETHER_CDEV_IOCTL_REQUEST]
                           : 0;
    if (result != AETHER_OK) {
        log_transport_error(session, " send op=", operation, request, result);
        return result;
    }
    for (;;) {
        aether_handle_t got = 0;
        result = receive(session, deadline, completion, reply, &got);
        if (result != AETHER_OK) {
            log_transport_error(session, " receive op=", operation, request,
                                result);
            return result;
        }
        if (completion->cookie == cookie &&
            reply->operation >= AETHER_CDEV_COPY_IN &&
            reply->operation <= AETHER_CDEV_FD_EXPORT) {
            serve_callback(session, completion, reply, got);
            if (got != 0)
                (void)aether_destroy_handle(got);
            continue;
        }
        if (reply->operation == operation && completion->cookie == cookie) {
            if (received != NULL)
                *received = got;
            else if (got != 0)
                (void)aether_destroy_handle(got);
            return reply->status;
        }
        if (got != 0)
            (void)aether_destroy_handle(got);
    }
}

static int attach(struct session *session) {
    int64_t handle = aether_memory_create(AETHER_CDEV_WINDOW_SIZE,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    session->window_memory = (aether_handle_t)handle;
    handle =
        aether_map_any(0, session->window_memory, 0, AETHER_CDEV_WINDOW_SIZE,
                       AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    session->window = (uint8_t *)(uintptr_t)handle;
    struct aether_cdev_control reply;
    struct aether_completion completion;
    aether_handle_t status = 0;
    int result = transact(session, AETHER_CDEV_ATTACH, NULL,
                          session->window_memory, AETHER_CDEV_WINDOW_SIZE,
                          now() + CLOSE_NS, &reply, &completion, &status);
    if (result == AETHER_OK && status == 0)
        result = AETHER_INVALID;
    if (result != AETHER_OK) {
        if (status != 0)
            (void)aether_destroy_handle(status);
        return result;
    }
    session->status_memory = status;
    handle = aether_map_any(0, status, 0, AETHER_PAGE_SIZE,
                            AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    session->status = (struct aether_cdev_status *)(uintptr_t)handle;
    return AETHER_OK;
}

/* Attach a process to a driver file, opening the device only on OPEN. */
static int session_connect(aether_handle_t endpoint, uint64_t owner,
                           uint32_t operation, uint32_t major, uint32_t minor,
                           int flags, struct session **out) {
    int result;
    struct session *session = ucalloc(1, sizeof(*session));
    if (session == NULL) {
        (void)aether_destroy_handle(endpoint);
        return AETHER_NO_MEMORY;
    }
    session->major = major;
    session->minor = minor;
    session->owner = owner;
    session->references = 1;
    ulock_init(&session->lock);
    struct reply_ends ends = {0};
    result = ends_open(&ends);
    session->queue = ends.queue;
    session->mapping = ends.mapping;
    session->reply = ends.channel;
    /* A device open can block. Attaching to an existing file is bounded. */
    uint64_t deadline = operation == AETHER_CDEV_OPEN ? 0 : now() + CLOSE_NS;
    uint64_t arguments[AETHER_CDEV_SLOTS] = {minor, (uint64_t)(uint32_t)flags};
    if (result == AETHER_OK)
        result = send_request(endpoint, operation, session->reply, 0, 1,
                              arguments, deadline);
    while (result == AETHER_OK) {
        if (deadline != 0 && now() >= deadline) {
            result = AETHER_TIMED_OUT;
            break;
        }
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive(session->queue, session->mapping,
                                      &completion, &capability);
        if (result == AETHER_BUSY) {
            result = aether_channel_status(endpoint);
            if (result == AETHER_OK)
                (void)aether_queue_wait(session->queue, session->mapping,
                                        now() + LIVENESS_NS);
            continue;
        }
        if (result != AETHER_OK)
            break;
        struct aether_cdev_control control;
        if (completion.sender_program != owner ||
            aether_cdev_decode(&completion, &control) != AETHER_OK ||
            control.operation != operation || completion.cookie != 1) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        result = control.status;
        if (result == AETHER_OK && capability == 0)
            result = AETHER_INVALID;
        if (result != AETHER_OK) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            break;
        }
        session->channel = capability;
        session->file = control.arguments[AETHER_CDEV_OPEN_FILE];
        session->token = control.arguments[AETHER_CDEV_OPEN_TOKEN];
        session->features = control.arguments[AETHER_CDEV_OPEN_FEATURES];
        result = receive(session, now() + CLOSE_NS, &completion, &control,
                         &session->answer_channel);
        if (result == AETHER_OK &&
            (control.operation != AETHER_CDEV_ANSWER_CHANNEL ||
             completion.cookie != 1 || session->answer_channel == 0))
            result = AETHER_INVALID;
        if (result == AETHER_OK)
            result = attach(session);
        break;
    }
    (void)aether_destroy_handle(endpoint);
    if (result != AETHER_OK) {
        session_free(session);
        return result;
    }
    *out = session;
    return AETHER_OK;
}

static int session_open(uint32_t major, uint32_t minor, int flags,
                        struct session **out) {
    aether_handle_t endpoint = 0;
    uint64_t owner = 0;
    struct endpoint *provider = NULL;
    ulock_lock(&table_lock);
    int result = endpoint_for(major, minor, &provider);
    if (result == AETHER_OK) {
        int64_t copy =
            aether_duplicate_handle(provider->channel, 0, AMBUS_CHANNEL_RIGHTS);
        owner = provider->owner;
        result = copy < 0 ? (int)copy : AETHER_OK;
        endpoint = copy < 0 ? 0 : (aether_handle_t)copy;
    }
    ulock_unlock(&table_lock);
    return result == AETHER_OK
               ? session_connect(endpoint, owner, AETHER_CDEV_OPEN, major,
                                 minor, flags, out)
               : result;
}

static int bind_file(int descriptor, struct session *session) {
    struct aether_posix_snapshot snapshot;
    int error = __aether_posix_state(descriptor, &snapshot);
    if (error != 0 || snapshot.object == 0)
        return error != 0 ? error : EBADF;

    struct aether_cdev_control reply;
    struct aether_completion completion;
    aether_handle_t share = 0;
    int status = transact(session, AETHER_CDEV_SHARE, NULL, 0, 0,
                          now() + CLOSE_NS, &reply, &completion, &share);
    if (status == AETHER_OK && share == 0)
        status = AETHER_INVALID;
    error = status == AETHER_OK ? 0 : cdev_errno(status);
    if (error == 0) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_FD_CDEV,
            .arguments = {(uint32_t)descriptor, snapshot.object},
        };
        error = __aether_posix_request(&control, share, 0, NULL, NULL);
    }
    if (share != 0)
        (void)aether_destroy_handle(share);
    if (error == 0)
        session->object = snapshot.object;
    return error;
}

static void session_close(struct session *session) {
    ulock_lock(&session->lock);
    struct aether_cdev_control reply;
    struct aether_completion completion;
    (void)transact(session, AETHER_CDEV_CLOSE, NULL, 0, 0, now() + CLOSE_NS,
                   &reply, &completion, NULL);
    ulock_unlock(&session->lock);
    session_free(session);
}

/* Drop one reference: a descriptor's, or a request's in flight. */
static void session_release(struct session *session) {
    ulock_lock(&table_lock);
    bool last = --session->references == 0;
    ulock_unlock(&table_lock);
    if (last)
        session_close(session);
}

static int install(int descriptor, struct session *session) {
    ulock_lock(&table_lock);
    struct session *old = uhashmap_remove(&sessions, (uint64_t)descriptor);
    bool stored = uhashmap_put(&sessions, (uint64_t)descriptor, session);
    ulock_unlock(&table_lock);
    if (old != NULL)
        session_release(old);
    return stored ? AETHER_OK : AETHER_NO_MEMORY;
}

int __aether_cdev_open(int descriptor, uint64_t device, uint32_t mode,
                       int flags) {
    uint32_t major = AETHER_DEVICE_MAJOR(device);
    if ((mode & 0170000U) != 0020000U || device == 0 ||
        served_by_posix(major) || (flags & O_PATH) != 0)
        return 0;
    struct session *session = NULL;
    int result =
        session_open(major, AETHER_DEVICE_MINOR(device), flags, &session);
    /* No provider, or one that does not own this minor: posix's device. */
    if (result == AETHER_NOT_FOUND)
        return 0;
    if (result != AETHER_OK)
        return cdev_errno(result);
    int error = bind_file(descriptor, session);
    if (error == 0 && install(descriptor, session) != AETHER_OK)
        error = ENOMEM;
    if (error != 0)
        session_release(session);
    return error;
}

bool __aether_cdev_known(int descriptor) {
    struct aether_posix_snapshot snapshot;
    return descriptor >= 0 && descriptor < (int)AETHER_POSIX_FD_LIMIT &&
           __aether_posix_state(descriptor, &snapshot) == 0 &&
           (snapshot.status_flags & AETHER_POSIX_CDEV) != 0;
}

/* Obtain a new peer for an inherited or received open description. */
static int adopt(int descriptor, uint64_t object, struct session **out) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_CDEV,
        .arguments = {(uint32_t)descriptor, object},
    };
    aether_handle_t endpoint = 0;
    int error = __aether_posix_request(&control, 0, 0, NULL, &endpoint);
    if (error != 0)
        return error;
    if (endpoint == 0)
        return EPROTO;
    uint64_t device = control.arguments[0];
    uint32_t major = AETHER_DEVICE_MAJOR(device);
    uint32_t minor = AETHER_DEVICE_MINOR(device);
    struct endpoint *provider = NULL;
    ulock_lock(&table_lock);
    int status = endpoint_for(major, minor, &provider);
    uint64_t owner = provider != NULL ? provider->owner : 0;
    ulock_unlock(&table_lock);
    /* A passed capability alone cannot authorize a callback into libc.
       Only the driver registered for this device can answer its requests. */
    if (status != AETHER_OK) {
        (void)aether_destroy_handle(endpoint);
        return cdev_errno(status);
    }
    struct session *session = NULL;
    status = session_connect(endpoint, owner, AETHER_CDEV_REOPEN, major, minor,
                             0, &session);
    if (status != AETHER_OK)
        return cdev_errno(status);
    session->object = object;

    ulock_lock(&table_lock);
    struct session *old = session_of(descriptor);
    if (old != NULL && old->object == object) {
        ++old->references;
        ulock_unlock(&table_lock);
        session_release(session);
        *out = old;
        return 0;
    }
    bool stored = uhashmap_put(&sessions, (uint64_t)descriptor, session);
    if (stored)
        ++session->references;
    ulock_unlock(&table_lock);
    if (stored && old != NULL)
        session_release(old);
    if (!stored) {
        session_release(session);
        return ENOMEM;
    }
    *out = session;
    return 0;
}

/* Hold a session across a request, even if the descriptor is closed. */
static struct session *session_ref(int descriptor, int *error) {
    *error = 0;
    struct aether_posix_snapshot snapshot;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT ||
        __aether_posix_state(descriptor, &snapshot) != 0 ||
        (snapshot.status_flags & AETHER_POSIX_CDEV) == 0)
        return NULL;

    ulock_lock(&table_lock);
    struct session *session = session_of(descriptor);
    if (session != NULL && session->object == snapshot.object)
        ++session->references;
    else
        session = NULL;
    ulock_unlock(&table_lock);
    if (session == NULL)
        *error = adopt(descriptor, snapshot.object, &session);
    return session;
}

static struct session *session_take(int descriptor, int *error) {
    struct session *session = session_ref(descriptor, error);
    if (session != NULL)
        ulock_lock(&session->lock);
    return session;
}

static void session_give(struct session *session) {
    ulock_unlock(&session->lock);
    session_release(session);
}

static int64_t session_ioctl(struct session *session, uint64_t exported_fd,
                             unsigned long request, void *argument) {
    size_t size = _IOC_SIZE(request);
    unsigned int direction = _IOC_DIR(request);
    if (size > AETHER_CDEV_ARGUMENT_MAX)
        return -EINVAL;
    if (size != 0 && argument == NULL)
        return -EFAULT;
    if ((direction & _IOC_WRITE) != 0)
        memcpy(session->window, argument, size);
    else
        memset(session->window, 0, size);
    uint64_t arguments[AETHER_CDEV_SLOTS] = {request, size, (uintptr_t)argument,
                                             exported_fd};
    struct aether_cdev_control reply;
    struct aether_completion completion;
    int status = transact(session, AETHER_CDEV_IOCTL, arguments, 0, 0, 0,
                          &reply, &completion, NULL);
    if (status != AETHER_OK)
        return -cdev_errno(status);
    if ((direction & _IOC_READ) != 0 && size != 0)
        memcpy(argument, session->window, size);
    return (int64_t)reply.arguments[AETHER_CDEV_IOCTL_RESULT];
}

bool __aether_cdev_ioctl(int descriptor, unsigned long request, void *argument,
                         int64_t *result) {
    int error;
    struct session *session = session_take(descriptor, &error);
    if (session == NULL) {
        *result = -error;
        return error != 0;
    }
    *result = session_ioctl(session, 0, request, argument);
    session_give(session);
    return true;
}

int64_t __aether_sync_file_ioctl(int fd, unsigned long request,
                                 void *argument) {
    struct aether_posix_control query = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MEMFD,
        .arguments = {(uint32_t)fd, AETHER_POSIX_SYNC_PROVIDER},
    };
    int error = __aether_posix_request(&query, 0, 0, NULL, NULL);
    if (error != 0)
        return error == ENOSYS || error == ENOTSUP || error == EINVAL ? -ENOTTY
                                                                      : -error;
    uint32_t card = drm_card_number((uint32_t)query.arguments[0]);
    struct session *session = NULL;
    ulock_lock(&table_lock);
    for (size_t i = 0; i < sessions.capacity; ++i) {
        struct session *candidate = sessions.entries[i].value;
        if (candidate && candidate->major == AETHER_MAJOR_DRM &&
            drm_card_number(candidate->minor) == card) {
            ++candidate->references;
            session = candidate;
            break;
        }
    }
    ulock_unlock(&table_lock);
    if (session == NULL) {
        int status = session_open(
            AETHER_MAJOR_DRM, card + AETHER_DRM_RENDER_BASE, O_RDWR, &session);
        if (status != AETHER_OK)
            return -cdev_errno(status);
    }
    ulock_lock(&session->lock);
    int64_t result =
        session_ioctl(session, (uint64_t)fd + 1, request, argument);
    session_give(session);
    return result;
}

bool __aether_cdev_write(int descriptor, const void *buffer, size_t size,
                         ssize_t *actual, int *error) {
    struct session *session = session_take(descriptor, error);
    if (session == NULL) {
        *actual = 0;
        return *error != 0;
    }
    if (!(session->features & AETHER_CDEV_FEATURE_WRITE)) {
        session_give(session);
        return false;
    }
    if (size > AETHER_CDEV_WINDOW_SIZE)
        size = AETHER_CDEV_WINDOW_SIZE;
    if (size)
        memcpy(session->window, buffer, size);
    uint64_t arguments[AETHER_CDEV_SLOTS] = {size};
    struct aether_cdev_control reply;
    struct aether_completion completion;
    int status = transact(session, AETHER_CDEV_WRITE, arguments, 0, 0, 0,
                          &reply, &completion, NULL);
    int64_t moved =
        status == AETHER_OK ? (int64_t)reply.arguments[0] : -cdev_errno(status);
    *error = moved < -INT_MAX || moved > (int64_t)size ? EIO
             : moved < 0                               ? (int)-moved
                                                       : 0;
    *actual = *error ? 0 : (ssize_t)moved;
    session_give(session);
    return true;
}

bool __aether_cdev_read(int descriptor, void *buffer, size_t size,
                        ssize_t *actual, int *error) {
    struct session *session = session_take(descriptor, error);
    if (session == NULL) {
        *actual = 0;
        return *error != 0;
    }
    bool wait = true;
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state(descriptor, &snapshot) == 0)
        wait = (snapshot.status_flags & AETHER_POSIX_NONBLOCK) == 0;
    if (size > AETHER_CDEV_WINDOW_SIZE)
        size = AETHER_CDEV_WINDOW_SIZE;
    *actual = 0;
    *error = 0;
    for (;;) {
        uint32_t sequence = atomic_load(&session->status->sequence);
        uint64_t arguments[AETHER_CDEV_SLOTS] = {size};
        struct aether_cdev_control reply;
        struct aether_completion completion;
        int status = transact(session, AETHER_CDEV_READ, arguments, 0, 0, 0,
                              &reply, &completion, NULL);
        if (status != AETHER_OK) {
            *error = cdev_errno(status);
            break;
        }
        int64_t moved = (int64_t)reply.arguments[0];
        if (moved < 0) {
            *error = (int)-moved;
            break;
        }
        if (moved > 0) {
            memcpy(buffer, session->window, (size_t)moved);
            *actual = (ssize_t)moved;
            break;
        }
        if (!wait || size == 0) {
            *error = size == 0 ? 0 : EAGAIN;
            break;
        }
        if ((atomic_load(&session->status->ready) & AETHER_CDEV_HANGUP) != 0)
            break;
        (void)aether_futex_wait((const uint32_t *)&session->status->sequence,
                                sequence, now() + LIVENESS_NS);
    }
    session_give(session);
    return true;
}

bool __aether_cdev_poll(int descriptor, int writing, int *ready) {
    int error;
    struct session *session = session_ref(descriptor, &error);
    if (session == NULL) {
        *ready = error != 0;
        return error != 0;
    }
    struct aether_cdev_status *status = session->status;
    __aether_poll_word((const uint32_t *)&status->sequence);
    uint32_t bits = atomic_load(&status->ready);
    if (!writing && (bits & AETHER_CDEV_PULSE) != 0)
        bits |= atomic_fetch_and(&status->ready, ~AETHER_CDEV_PULSE) &
                        AETHER_CDEV_PULSE
                    ? AETHER_CDEV_READABLE
                    : 0;
    if (aether_channel_status(session->channel) != AETHER_OK)
        bits |= AETHER_CDEV_HANGUP;
    *ready =
        (bits & AETHER_CDEV_HANGUP) != 0 ||
        (bits & (writing ? AETHER_CDEV_WRITABLE : AETHER_CDEV_READABLE)) != 0;
    session_release(session);
    return true;
}

static uint32_t access_of(int prot) {
    if (prot == PROT_NONE)
        return 0;
    return AETHER_PROT_READ |
           ((prot & PROT_WRITE) != 0 ? AETHER_PROT_WRITE : 0) |
           ((prot & PROT_EXEC) != 0 ? AETHER_PROT_EXECUTE : 0);
}

struct range {
    aether_handle_t memory;
    uint64_t offset, length;
};

/* Lay the driver's ranges side by side in one reservation. */
static int place(void *address, size_t length, int prot, int flags,
                 struct range *ranges, size_t count, void **window) {
    uint64_t base = (uintptr_t)address;
    if ((flags & MAP_FIXED) == 0) {
        const struct aether_map_options reserve = {
            .version = AETHER_MAP_OPTIONS_VERSION,
            .flags = AETHER_MAP_ANONYMOUS,
            .hint = (uintptr_t)address,
            .length = length};
        int64_t placed = aether_map(&reserve);
        if (placed < 0)
            return (int)placed;
        base = (uint64_t)placed;
    }
    uint64_t at = 0;
    int result = AETHER_OK;
    for (size_t index = 0; index < count && result == AETHER_OK; ++index) {
        const struct aether_map_options options = {
            .version = AETHER_MAP_OPTIONS_VERSION,
            .flags = AETHER_MAP_FIXED | AETHER_MAP_REPLACE,
            .memory = ranges[index].memory,
            .hint = base + at,
            .offset = ranges[index].offset,
            .length = ranges[index].length,
            .protections = access_of(prot)};
        int64_t placed = aether_map(&options);
        if (placed < 0)
            result = (int)placed;
        at += ranges[index].length;
    }
    if (result != AETHER_OK) {
        if ((flags & MAP_FIXED) == 0)
            (void)aether_unmap(0, base, length);
        return result;
    }
    __aether_window_forget((uintptr_t)base, length);
    *window = (void *)(uintptr_t)base;
    return AETHER_OK;
}

bool __aether_cdev_map(int descriptor, void *address, size_t length, int prot,
                       int flags, uint64_t offset, void **window, int *error) {
    struct session *session = session_take(descriptor, error);
    if (session == NULL)
        return *error != 0;
    *error = 0;
    length = (length + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    if ((flags & MAP_SHARED) == 0 || length == 0 ||
        (offset & (AETHER_PAGE_SIZE - 1)) != 0 ||
        ((flags & MAP_FIXED) != 0 && address == NULL)) {
        *error = EINVAL;
        session_give(session);
        return true;
    }
    uint64_t arguments[AETHER_CDEV_SLOTS] = {offset, length, access_of(prot)};
    struct aether_cdev_control reply;
    struct aether_completion completion;
    aether_handle_t memory = 0;
    int status = transact(session, AETHER_CDEV_MMAP, arguments, 0, 0, 0, &reply,
                          &completion, &memory);
    uint64_t count =
        status == AETHER_OK ? reply.arguments[AETHER_CDEV_MMAP_RANGE_COUNT] : 0;
    struct range *ranges = count != 0 && count <= length / AETHER_PAGE_SIZE
                               ? ucalloc((size_t)count, sizeof(*ranges))
                               : NULL;
    if (status == AETHER_OK && ranges == NULL)
        status = count == 0 ? AETHER_INVALID : AETHER_NO_MEMORY;
    /* The first range came with the reply; the rest follow it. */
    uint64_t total = 0;
    for (uint64_t index = 0; status == AETHER_OK && index < count; ++index) {
        if (index != 0) {
            status = receive(session, now() + CLOSE_NS, &completion, &reply,
                             &memory);
            if (status == AETHER_OK && reply.operation != AETHER_CDEV_MMAP)
                status = AETHER_INVALID;
        }
        if (status != AETHER_OK)
            break;
        ranges[index] =
            (struct range){memory, reply.arguments[0], reply.arguments[1]};
        memory = 0;
        if (ranges[index].memory == 0 || ranges[index].length == 0 ||
            (ranges[index].length & (AETHER_PAGE_SIZE - 1)) != 0)
            status = AETHER_INVALID;
        total += ranges[index].length;
    }
    if (status == AETHER_OK && total != length)
        status = AETHER_INVALID;
    if (status == AETHER_OK)
        status =
            place(address, length, prot, flags, ranges, (size_t)count, window);
    if (memory != 0)
        (void)aether_destroy_handle(memory);
    for (uint64_t index = 0; ranges != NULL && index < count; ++index)
        if (ranges[index].memory != 0)
            (void)aether_destroy_handle(ranges[index].memory);
    ufree(ranges);
    if (status != AETHER_OK)
        *error = status == AETHER_NOT_SUPPORTED ? ENODEV : cdev_errno(status);
    session_give(session);
    return true;
}

void __aether_cdev_close(int descriptor) {
    if (descriptor < 0 || sessions.count == 0)
        return;
    ulock_lock(&table_lock);
    struct session *session = uhashmap_remove(&sessions, (uint64_t)descriptor);
    ulock_unlock(&table_lock);
    if (session != NULL)
        session_release(session);
}

void __aether_cdev_dup(int descriptor, int copy) {
    if (descriptor < 0 || copy < 0 || descriptor == copy)
        return;
    ulock_lock(&table_lock);
    struct session *session = session_of(descriptor);
    if (session != NULL)
        ++session->references;
    ulock_unlock(&table_lock);
    if (session == NULL) {
        /* The old occupant of `copy` was closed by the dup. */
        __aether_cdev_close(copy);
        return;
    }
    if (install(copy, session) != AETHER_OK)
        session_release(session);
}

void __aether_cdev_fork_child(void) {
    /* Every handle named here is the parent's; forget them unclosed. */
    sessions = (struct uhashmap){0};
    endpoints = (struct uhashmap){0};
    ulock_init(&table_lock);
}
