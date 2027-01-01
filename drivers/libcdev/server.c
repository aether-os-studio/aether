#include <cdev-server.h>

#include <aether/ambus.h>
#include <aether/hashmap.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

#define ENDPOINT_QUEUE 32U
#define FILE_QUEUE 8U
#define THREAD_STACK (256U * 1024U)
/* How long a file waits before checking that its client is still there. */
#define LIVENESS_NS UINT64_C(1000000000)
#define CALLBACK_NS UINT64_C(30000000000)
#define REGISTER_NS UINT64_C(5000000000)
#define REGISTER_COOKIE UINT64_C(0x63646576)
#define CDEV_EFAULT 14
#define CDEV_ENOTTY 25
#define CDEV_EINVAL 22
#define CDEV_EBADF 9
#define CDEV_ENOMEM 12
#define CDEV_EIO 5

struct cdev_server {
    aether_handle_t queue, channel;
    const struct aether_queue_header *mapping;
    const struct cdev_ops *ops;
    void *context;
    uint32_t major;
    struct ulock lock;
    struct uhashmap files;
    uint64_t next_file;
    aether_handle_t thread;
    struct cdev_server *next;
};

struct cdev_peer {
    struct cdev_peer *next;
    uint64_t tag, program;
    aether_handle_t session, reply, answer, window;
    uint8_t *window_map;
};

struct cdev_file {
    struct cdev_server *server;
    uint64_t id, token, thread_id, next_peer;
    uint32_t minor, flags;
    atomic_size_t references;
    aether_handle_t queue, answers, thread, share, status_memory;
    const struct aether_queue_header *mapping, *answer_mapping;
    struct aether_cdev_status *status;
    struct cdev_peer *peers, *peer;
    void *private, *stack;
    bool opened, in_request, bound;
    uint64_t cookie, ioctl_pointer;
};

/* Which file each service thread belongs to, by kernel thread identifier. */
static struct ulock threads_lock = ULOCK_INITIALIZER;
/* Every server of this process, so a request can name another's files. */
static struct ulock servers_lock = ULOCK_INITIALIZER;
static struct cdev_server *servers;
static struct uhashmap threads;
static size_t page_size;

/* Threads that have exited or are about to; their stacks go once dead. */
struct grave {
    struct grave *next;
    aether_handle_t thread;
    void *stack;
};
static struct grave *graves;
static _Atomic uint64_t token_state;

static void fail(const char *message) {
    aether_log_panic(message, strlen(message));
}

static uint64_t thread_identifier(void) {
    struct aether_thread_info info;
    return aether_thread_info(AETHER_CURRENT_THREAD, &info) == AETHER_OK
               ? info.identifier
               : 0;
}

static void reap(void) {
    ulock_lock(&threads_lock);
    struct grave **link = &graves;
    while (*link != NULL) {
        struct grave *grave = *link;
        struct aether_thread_info info;
        if (aether_thread_info(grave->thread, &info) == AETHER_OK &&
            info.state != AETHER_THREAD_DEAD) {
            link = &grave->next;
            continue;
        }
        *link = grave->next;
        (void)aether_destroy_handle(grave->thread);
        ufree(grave->stack);
        ufree(grave);
    }
    ulock_unlock(&threads_lock);
}

/* File tokens only guard against guessing; the program check is the gate. */
static uint64_t next_token(void) {
    uint64_t value =
        atomic_fetch_add(&token_state, UINT64_C(0x9e3779b97f4a7c15));
    value ^= (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

/* The handle is stored before the thread runs, which may exit at once. */
static int spawn(struct cdev_server *server, void (*entry)(void *),
                 void *argument, void **stack, aether_handle_t *handle) {
    if (server->ops->start_thread)
        return server->ops->start_thread(entry, argument);
    reap();
    *stack = umalloc(THREAD_STACK);
    if (*stack == NULL)
        return AETHER_NO_MEMORY;
    struct aether_thread_options options = {
        .address_space = AETHER_CURRENT_SPACE,
        .handle_space = AETHER_CURRENT_SPACE,
        .entry = (uintptr_t)entry,
        .stack = aether_thread_entry_stack((uintptr_t)*stack + THREAD_STACK),
        .argument = (uintptr_t)argument,
        .cpu = AETHER_CPU_ANY,
        .reserved = AETHER_THREAD_SERVICE};
    int64_t thread = aether_thread_create(&options);
    if (thread < 0) {
        ufree(*stack);
        *stack = NULL;
        return (int)thread;
    }
    *handle = (aether_handle_t)thread;
    int result = aether_unblock_thread(*handle);
    if (result != AETHER_OK) {
        (void)aether_stop_thread(*handle, 0);
        (void)aether_destroy_handle(*handle);
        *handle = 0;
        ufree(*stack);
        *stack = NULL;
    }
    return result;
}

static uint64_t deadline_after(uint64_t interval) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0)
        return AETHER_WAIT_FOREVER;
    return (uint64_t)now + interval;
}

static struct cdev_file *current(void) {
    uint64_t identifier = thread_identifier();
    ulock_lock(&threads_lock);
    struct cdev_file *file =
        identifier != 0 ? uhashmap_get(&threads, identifier) : NULL;
    ulock_unlock(&threads_lock);
    return file;
}

struct cdev_file *cdev_current_file(void) {
    struct cdev_file *file = current();
    return file != NULL && file->in_request ? file : NULL;
}

uint64_t cdev_current_program(void) {
    struct cdev_file *file = cdev_current_file();
    return file != NULL ? cdev_file_program(file) : 0;
}

bool cdev_in_request(void) { return cdev_current_file() != NULL; }

void *cdev_file_private(const struct cdev_file *file) { return file->private; }

uint32_t cdev_file_minor(const struct cdev_file *file) { return file->minor; }

uint64_t cdev_file_program(const struct cdev_file *file) {
    return file->peer != NULL ? file->peer->program : 0;
}

bool cdev_file_get(struct cdev_file *file) {
    size_t users = atomic_load(&file->references);
    do {
        if (users == 0 || users == SIZE_MAX)
            return false;
    } while (
        !atomic_compare_exchange_weak(&file->references, &users, users + 1));
    return true;
}

static void peer_free(struct cdev_peer *peer) {
    if (peer->session != 0)
        (void)aether_channel_close(peer->session);
    if (peer->answer != 0)
        (void)aether_channel_close(peer->answer);
    if (peer->window_map != NULL)
        (void)aether_unmap(0, (uintptr_t)peer->window_map,
                           AETHER_CDEV_WINDOW_SIZE);
    aether_handle_t handles[] = {peer->session, peer->reply, peer->answer,
                                 peer->window};
    for (size_t index = 0; index < sizeof(handles) / sizeof(*handles); ++index)
        if (handles[index] != 0)
            (void)aether_destroy_handle(handles[index]);
    ufree(peer);
}

static void file_free(struct cdev_file *file) {
    while (file->peers != NULL) {
        struct cdev_peer *peer = file->peers;
        file->peers = peer->next;
        peer_free(peer);
    }
    if (file->share != 0)
        (void)aether_channel_close(file->share);
    if (file->status != NULL)
        (void)aether_unmap(0, (uintptr_t)file->status, page_size);
    if (file->mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)file->mapping,
                           file->mapping->mapping_size);
    if (file->answer_mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)file->answer_mapping,
                           file->answer_mapping->mapping_size);
    aether_handle_t handles[] = {file->status_memory, file->share, file->queue,
                                 file->answers};
    for (size_t index = 0; index < sizeof(handles) / sizeof(*handles); ++index)
        if (handles[index] != 0)
            (void)aether_destroy_handle(handles[index]);
    ufree(file);
}

void cdev_file_put(struct cdev_file *file) {
    if (file != NULL && atomic_fetch_sub(&file->references, 1) == 1)
        file_free(file);
}

void cdev_file_ready(struct cdev_file *file, uint32_t set, uint32_t clear) {
    if (file == NULL || file->status == NULL)
        return;
    uint32_t ready = atomic_load(&file->status->ready);
    while (!atomic_compare_exchange_weak(&file->status->ready, &ready,
                                         (ready & ~clear) | set))
        ;
    atomic_fetch_add_explicit(&file->status->sequence, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&file->status->sequence,
                            UINT32_MAX);
}

static int send_reply(aether_handle_t channel, uint32_t operation,
                      int32_t status, aether_handle_t capability,
                      uint64_t length, uint64_t cookie,
                      const uint64_t *arguments) {
    int result = aether_cdev_send(channel, operation, status, capability,
                                  length, cookie, arguments);
    if (result != AETHER_BUSY)
        return result;

    /* Claiming a capability can briefly hold the queue's producer lock. */
    uint64_t deadline = deadline_after(LIVENESS_NS);
    do {
        (void)aether_yield();
        result = aether_cdev_send(channel, operation, status, capability,
                                  length, cookie, arguments);
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    return result;
}

static int reply(struct cdev_file *file, uint32_t operation, int32_t status,
                 aether_handle_t capability, uint64_t length,
                 const uint64_t *arguments) {
    return send_reply(file->peer->reply, operation, status, capability, length,
                      file->cookie, arguments);
}

/* Requests from other peers stay queued while a callback is outstanding. */
static int await_answer(struct cdev_file *file,
                        struct aether_cdev_control *control,
                        aether_handle_t *capability) {
    uint64_t deadline = deadline_after(CALLBACK_NS);
    for (;;) {
        struct aether_completion completion;
        aether_handle_t received = 0;
        int result = aether_queue_receive(file->answers, file->answer_mapping,
                                          &completion, &received);
        if (result == AETHER_BUSY) {
            if (aether_channel_status(file->peer->reply) != AETHER_OK)
                return AETHER_CLOSED;
            int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (now >= 0 && (uint64_t)now >= deadline)
                return AETHER_TIMED_OUT;
            (void)aether_queue_wait(file->answers, file->answer_mapping,
                                    deadline_after(LIVENESS_NS));
            continue;
        }
        if (result != AETHER_OK)
            return result;
        result = aether_cdev_decode(&completion, control);
        if (result != AETHER_OK || control->operation != AETHER_CDEV_ANSWER ||
            completion.tag != file->peer->tag ||
            completion.sender_program != file->peer->program ||
            completion.cookie != file->cookie) {
            if (received != 0)
                (void)aether_destroy_handle(received);
            continue;
        }
        if (result == AETHER_OK && capability != NULL)
            *capability = received;
        else if (received != 0)
            (void)aether_destroy_handle(received);
        return result == AETHER_OK ? control->status : result;
    }
}

static int callback(uint32_t operation, const uint64_t *arguments,
                    struct aether_cdev_control *answer,
                    aether_handle_t capability, uint64_t length,
                    aether_handle_t *received) {
    struct cdev_file *file = cdev_current_file();
    if (file == NULL || file->peer == NULL || file->peer->window_map == NULL)
        return AETHER_NOT_SUPPORTED;
    int result =
        reply(file, operation, AETHER_OK, capability, length, arguments);
    if (result != AETHER_OK)
        return result;
    return await_answer(file, answer, received);
}

#define SCRATCH (AETHER_CDEV_WINDOW_SIZE - AETHER_CDEV_SCRATCH_OFFSET)

int cdev_copy_in(void *destination, uint64_t source, size_t length) {
    struct cdev_file *file = cdev_current_file();
    if (file == NULL)
        return AETHER_NOT_SUPPORTED;
    for (size_t done = 0; done < length;) {
        size_t chunk = length - done < SCRATCH ? length - done : SCRATCH;
        uint64_t arguments[AETHER_CDEV_SLOTS] = {source + done, chunk,
                                                 AETHER_CDEV_SCRATCH_OFFSET};
        struct aether_cdev_control answer;
        int result =
            callback(AETHER_CDEV_COPY_IN, arguments, &answer, 0, 0, NULL);
        if (result != AETHER_OK)
            return result;
        memcpy((uint8_t *)destination + done,
               file->peer->window_map + AETHER_CDEV_SCRATCH_OFFSET, chunk);
        done += chunk;
    }
    return AETHER_OK;
}

int cdev_copy_out(uint64_t destination, const void *source, size_t length) {
    struct cdev_file *file = cdev_current_file();
    if (file == NULL)
        return AETHER_NOT_SUPPORTED;
    for (size_t done = 0; done < length;) {
        size_t chunk = length - done < SCRATCH ? length - done : SCRATCH;
        memcpy(file->peer->window_map + AETHER_CDEV_SCRATCH_OFFSET,
               (const uint8_t *)source + done, chunk);
        uint64_t arguments[AETHER_CDEV_SLOTS] = {destination + done, chunk,
                                                 AETHER_CDEV_SCRATCH_OFFSET};
        struct aether_cdev_control answer;
        int result =
            callback(AETHER_CDEV_COPY_OUT, arguments, &answer, 0, 0, NULL);
        if (result != AETHER_OK)
            return result;
        done += chunk;
    }
    return AETHER_OK;
}

struct cdev_file *cdev_file_from_fd_of(int fd, uint32_t major) {
    struct cdev_file *file = cdev_current_file();
    if (file == NULL || fd < 0)
        return NULL;
    struct cdev_server *server = file->server;
    if (major != server->major) {
        ulock_lock(&servers_lock);
        server = servers;
        while (server != NULL && server->major != major)
            server = server->next;
        ulock_unlock(&servers_lock);
        if (server == NULL)
            return NULL;
    }
    uint64_t arguments[AETHER_CDEV_SLOTS] = {(uint64_t)(uint32_t)fd, major};
    struct aether_cdev_control answer;
    if (callback(AETHER_CDEV_FILE, arguments, &answer, 0, 0, NULL) != AETHER_OK)
        return NULL;
    ulock_lock(&server->lock);
    struct cdev_file *found = uhashmap_get(&server->files, answer.arguments[0]);
    struct cdev_peer *peer = found != NULL ? found->peers : NULL;
    while (peer != NULL && peer->program != file->peer->program)
        peer = peer->next;
    if (peer == NULL || found->token != answer.arguments[1] ||
        !cdev_file_get(found))
        found = NULL;
    ulock_unlock(&server->lock);
    return found;
}

struct cdev_file *cdev_file_from_fd(int fd) {
    struct cdev_file *file = cdev_current_file();
    return file != NULL ? cdev_file_from_fd_of(fd, file->server->major) : NULL;
}

int cdev_next_fd(unsigned int first) {
    if (first >= AETHER_CDEV_FD_LIMIT)
        return -1;
    uint64_t arguments[AETHER_CDEV_SLOTS] = {[AETHER_CDEV_FILE_FD] = first,
                                             [AETHER_CDEV_FILE_NEXT] = 1};
    struct aether_cdev_control answer = {0};
    int ret = callback(AETHER_CDEV_FILE, arguments, &answer, 0, 0, NULL);
    /* Older clients only implement exact lookup. Let the caller probe each
     * candidate with its usual file/token/owner checks. */
    if (!answer.arguments[AETHER_CDEV_FILE_NEXT])
        return ret == AETHER_OK || ret == AETHER_NOT_FOUND ? (int)first : -1;
    uint64_t fd = answer.arguments[AETHER_CDEV_FILE_FD];
    return ret == AETHER_OK && fd >= first && fd < AETHER_CDEV_FD_LIMIT
               ? (int)fd
               : -1;
}

static int fd_memory(int fd, uint32_t kind, aether_handle_t *memory,
                     uint64_t *size) {
    uint64_t arguments[AETHER_CDEV_SLOTS] = {(uint64_t)(uint32_t)fd, kind};
    struct aether_cdev_control answer;
    aether_handle_t received = 0;
    int result =
        callback(AETHER_CDEV_FD_MEMORY, arguments, &answer, 0, 0, &received);
    if (result != AETHER_OK) {
        if (received != 0)
            (void)aether_destroy_handle(received);
        return result;
    }
    if (received == 0)
        return AETHER_INVALID;
    if (kind == AETHER_CDEV_MEMORY_EVENTFD &&
        (answer.arguments[0] != AETHER_PAGE_SIZE ||
         answer.arguments[2] != kind)) {
        (void)aether_destroy_handle(received);
        return AETHER_INVALID;
    }
    *memory = received;
    *size = answer.arguments[0];
    return AETHER_OK;
}

int cdev_fd_memory(int fd, aether_handle_t *memory, uint64_t *size) {
    return fd_memory(fd, AETHER_CDEV_EXPORT_DMABUF, memory, size);
}

int cdev_fd_sync_memory(int fd, aether_handle_t *memory) {
    uint64_t size;
    return fd_memory(fd, AETHER_CDEV_EXPORT_SYNC, memory, &size);
}

int cdev_fd_eventfd_memory(int fd, aether_handle_t *memory) {
    uint64_t size;
    return fd_memory(fd, AETHER_CDEV_MEMORY_EVENTFD, memory, &size);
}

static int export_fd(aether_handle_t memory, uint64_t size, uint32_t flags,
                     uint32_t kind, int *fd) {
    uint64_t arguments[AETHER_CDEV_SLOTS] = {size, flags, kind};
    struct aether_cdev_control answer;
    int result =
        callback(AETHER_CDEV_FD_EXPORT, arguments, &answer, memory, size, NULL);
    if (result == AETHER_OK)
        *fd = (int)answer.arguments[0];
    return result;
}

int cdev_fd_export(aether_handle_t memory, uint64_t size, uint32_t flags,
                   int *fd) {
    return export_fd(memory, size, flags, AETHER_CDEV_EXPORT_DMABUF, fd);
}

int cdev_fd_export_sync(aether_handle_t state, uint64_t size, int *fd) {
    return export_fd(state, size, 0, AETHER_CDEV_EXPORT_SYNC, fd);
}

uint64_t cdev_ioctl_pointer(const struct cdev_file *file) {
    return file->ioctl_pointer;
}

static int serve_ioctl(struct cdev_file *file,
                       const struct aether_cdev_control *control) {
    uint64_t request = control->arguments[AETHER_CDEV_IOCTL_REQUEST];
    uint64_t size = control->arguments[AETHER_CDEV_IOCTL_SIZE];
    uint64_t fd = control->arguments[AETHER_CDEV_IOCTL_EXPORTED_FD];
    const struct cdev_ops *ops = file->server->ops;
    int64_t result = -CDEV_EFAULT;
    file->ioctl_pointer = control->arguments[AETHER_CDEV_IOCTL_POINTER];
    uint8_t *window = file->peer->window_map;
    if (window != NULL && size <= AETHER_CDEV_ARGUMENT_MAX) {
        if (fd != 0) {
            result = fd > AETHER_CDEV_FD_LIMIT ? -CDEV_EBADF
                     : ops->fd_ioctl
                         ? ops->fd_ioctl(file->private, (int)(fd - 1), request,
                                         window, (size_t)size)
                         : -CDEV_ENOTTY;
        } else {
            result = ops->ioctl ? ops->ioctl(file->private, file, request,
                                             window, (size_t)size)
                                : -CDEV_ENOTTY;
        }
    }
    file->ioctl_pointer = 0;
    uint64_t arguments[AETHER_CDEV_SLOTS] = {(uint64_t)result};
    return reply(file, AETHER_CDEV_IOCTL, AETHER_OK, 0, 0, arguments);
}

static int serve_mmap(struct cdev_file *file,
                      const struct aether_cdev_control *control) {
    struct cdev_mapping mapping = {0};
    int result =
        file->server->ops->mmap != NULL
            ? file->server->ops->mmap(
                  file->private, file,
                  control->arguments[AETHER_CDEV_MMAP_OFFSET],
                  control->arguments[AETHER_CDEV_MMAP_LENGTH],
                  (uint32_t)control->arguments[AETHER_CDEV_MMAP_PROT], &mapping)
            : AETHER_NOT_SUPPORTED;
    if (result != AETHER_OK || mapping.count == 0) {
        ufree(mapping.ranges);
        return reply(file, AETHER_CDEV_MMAP,
                     result != AETHER_OK ? result : AETHER_INVALID, 0, 0, NULL);
    }
    /* One answer per range, each carrying its own memory object. */
    for (size_t index = 0; index < mapping.count; ++index) {
        const struct cdev_range *range = &mapping.ranges[index];
        uint64_t arguments[AETHER_CDEV_SLOTS] = {range->offset, range->length,
                                                 mapping.count, index};
        arguments[AETHER_CDEV_MMAP_READONLY] =
            !(control->arguments[AETHER_CDEV_MMAP_PROT] & AETHER_PROT_WRITE);
        int sent = reply(file, AETHER_CDEV_MMAP, AETHER_OK, range->memory,
                         range->offset + range->length, arguments);
        if (sent != AETHER_OK) {
            result = reply(file, AETHER_CDEV_MMAP, sent, 0, 0, NULL);
            break;
        }
    }
    for (size_t index = 0; index < mapping.count; ++index)
        if (!mapping.ranges[index].borrowed)
            (void)aether_destroy_handle(mapping.ranges[index].memory);
    ufree(mapping.ranges);
    return result;
}

static int serve_attach(struct cdev_file *file, aether_handle_t window) {
    struct cdev_peer *peer = file->peer;
    int64_t mapped = AETHER_INVALID;
    if (window != 0 && peer->window == 0)
        mapped = aether_map_any(0, window, 0, AETHER_CDEV_WINDOW_SIZE,
                                AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped >= 0) {
        peer->window = window;
        peer->window_map = (uint8_t *)(uintptr_t)mapped;
    } else if (window != 0) {
        (void)aether_destroy_handle(window);
    }
    return mapped < 0
               ? reply(file, AETHER_CDEV_ATTACH, (int32_t)mapped, 0, 0, NULL)
               : reply(file, AETHER_CDEV_ATTACH, AETHER_OK, file->status_memory,
                       page_size, NULL);
}

static int serve_transfer(struct cdev_file *file,
                          const struct aether_cdev_control *control) {
    uint64_t size = control->arguments[0];
    int64_t result = -CDEV_EINVAL;
    const struct cdev_ops *ops = file->server->ops;
    uint8_t *window = file->peer->window_map;
    if (window != NULL && size <= AETHER_CDEV_WINDOW_SIZE) {
        if (control->operation == AETHER_CDEV_READ && ops->read)
            result = ops->read(file->private, file, window, (size_t)size);
        if (control->operation == AETHER_CDEV_WRITE && ops->write)
            result =
                (file->flags & AETHER_CDEV_ACCMODE) == AETHER_CDEV_RDONLY
                    ? -CDEV_EBADF
                    : ops->write(file->private, file, window, (size_t)size);
        if (result > (int64_t)size)
            result = -CDEV_EIO;
    }
    uint64_t arguments[AETHER_CDEV_SLOTS] = {(uint64_t)result};
    return reply(file, control->operation, AETHER_OK, 0, 0, arguments);
}

static int add_peer(struct cdev_file *file, aether_handle_t channel,
                    uint64_t program) {
    struct cdev_peer *peer = ucalloc(1, sizeof(*peer));
    if (peer == NULL)
        return AETHER_NO_MEMORY;
    peer->program = program;
    peer->tag = ++file->next_peer;
    int64_t handle = aether_channel_create_tagged(file->queue, peer->tag);
    if (handle >= 0) {
        peer->session = (aether_handle_t)handle;
        handle = aether_channel_create_tagged(file->answers, peer->tag);
    }
    if (handle < 0) {
        peer_free(peer);
        return (int)handle;
    }
    peer->reply = channel;
    peer->answer = (aether_handle_t)handle;
    ulock_lock(&file->server->lock);
    peer->next = file->peers;
    file->peers = peer;
    ulock_unlock(&file->server->lock);
    file->peer = peer;
    return AETHER_OK;
}

static void drop_peer(struct cdev_file *file, struct cdev_peer *peer) {
    ulock_lock(&file->server->lock);
    struct cdev_peer **link = &file->peers;
    while (*link != peer)
        link = &(*link)->next;
    *link = peer->next;
    ulock_unlock(&file->server->lock);
    peer_free(peer);
}

static int reply_open(struct cdev_file *file, uint32_t operation, int result) {
    const uint64_t arguments[AETHER_CDEV_SLOTS] = {
        file->id, file->token,
        file->server->ops->write ? AETHER_CDEV_FEATURE_WRITE : 0};
    int sent =
        reply(file, operation, result,
              result == AETHER_OK ? file->peer->session : 0, 0, arguments);
    if (result == AETHER_OK && sent == AETHER_OK)
        sent = reply(file, AETHER_CDEV_ANSWER_CHANNEL, AETHER_OK,
                     file->peer->answer, 0, NULL);
    return sent;
}

static void reopen_file(struct cdev_file *file,
                        const struct aether_completion *completion,
                        aether_handle_t *capability) {
    aether_handle_t channel = *capability;
    int result = add_peer(file, channel, completion->sender_program);
    if (result != AETHER_OK) {
        (void)send_reply(channel, AETHER_CDEV_REOPEN, result, 0, 0,
                         completion->cookie, NULL);
        return;
    }
    *capability = 0;
    file->cookie = completion->cookie;
    if (reply_open(file, AETHER_CDEV_REOPEN, AETHER_OK) != AETHER_OK)
        drop_peer(file, file->peer);
    file->peer = NULL;
}

static int serve_request(struct cdev_file *file,
                         const struct aether_cdev_control *control,
                         aether_handle_t *capability) {
    switch (control->operation) {
    case AETHER_CDEV_ATTACH: {
        aether_handle_t window = *capability;
        *capability = 0;
        return serve_attach(file, window);
    }
    case AETHER_CDEV_IOCTL:
        return serve_ioctl(file, control);
    case AETHER_CDEV_MMAP:
        return serve_mmap(file, control);
    case AETHER_CDEV_READ:
    case AETHER_CDEV_WRITE:
        return serve_transfer(file, control);
    case AETHER_CDEV_SHARE:
        return file->peer->tag == 1 && !file->bound
                   ? reply(file, AETHER_CDEV_SHARE, AETHER_OK, file->share, 0,
                           NULL)
                   : reply(file, AETHER_CDEV_SHARE, AETHER_NOT_SUPPORTED, 0, 0,
                           NULL);
    default:
        return reply(file, control->operation, AETHER_NOT_SUPPORTED, 0, 0,
                     NULL);
    }
}

static void file_main(void *argument) {
    struct cdev_file *file = argument;
    struct cdev_server *server = file->server;
    file->thread_id = thread_identifier();
    ulock_lock(&threads_lock);
    bool registered = uhashmap_reserve(&threads, threads.count + 1) &&
                      uhashmap_put(&threads, file->thread_id, file);
    ulock_unlock(&threads_lock);
    int result = registered ? AETHER_OK : AETHER_NO_MEMORY;
    file->in_request = true;
    if (result == AETHER_OK)
        result = server->ops->open(server->context, file, file->minor,
                                   file->flags, &file->private);
    file->in_request = false;
    file->opened = result == AETHER_OK;
    bool running =
        reply_open(file, AETHER_CDEV_OPEN, result) == AETHER_OK && file->opened;
    file->peer = NULL;
    while (running) {
        struct aether_queue_wait waits[2] = {
            {file->queue, aether_queue_sequence(file->mapping)}};
        if (server->ops->observe)
            server->ops->observe(file->private, file, &waits[1]);
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive(file->queue, file->mapping, &completion,
                                      &capability);
        if (result == AETHER_BUSY) {
            if (aether_channel_status(file->share) != AETHER_OK)
                break;
            for (struct cdev_peer *peer = file->peers, *next; peer != NULL;
                 peer = next) {
                next = peer->next;
                if (aether_channel_status(peer->reply) != AETHER_OK)
                    drop_peer(file, peer);
            }
            /* A binding may have arrived just before the opener went away. */
            if (aether_queue_sequence(file->mapping) != waits[0].sequence)
                continue;
            if (!file->bound && file->peers == NULL)
                break;
            (void)aether_wait_queues(waits, waits[1].queue ? 2 : 1,
                                     deadline_after(LIVENESS_NS));
            continue;
        }
        if (result != AETHER_OK)
            break;
        struct aether_cdev_control control;
        if (aether_cdev_decode(&completion, &control) == AETHER_OK) {
            if (completion.tag == 0) {
                if (control.operation == AETHER_CDEV_BIND && capability == 0)
                    file->bound = true;
                if (control.operation == AETHER_CDEV_REOPEN && file->bound &&
                    capability != 0 &&
                    completion.flags == AETHER_COMPLETION_CHANNEL)
                    reopen_file(file, &completion, &capability);
            } else {
                struct cdev_peer *peer = file->peers;
                while (peer != NULL && peer->tag != completion.tag)
                    peer = peer->next;
                if (peer != NULL &&
                    peer->program == completion.sender_program) {
                    file->peer = peer;
                    file->cookie = completion.cookie;
                    if (control.operation == AETHER_CDEV_CLOSE) {
                        if (!file->bound ||
                            aether_channel_status(file->share) != AETHER_OK)
                            running = false;
                        else {
                            (void)reply(file, AETHER_CDEV_CLOSE, AETHER_OK, 0,
                                        0, NULL);
                            drop_peer(file, peer);
                            file->peer = NULL;
                        }
                    } else {
                        file->in_request = true;
                        (void)serve_request(file, &control, &capability);
                        file->in_request = false;
                        file->peer = NULL;
                    }
                }
            }
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    ulock_lock(&server->lock);
    (void)uhashmap_remove(&server->files, file->id);
    ulock_unlock(&server->lock);
    /* The driver-private state belongs to this worker. Borrowers looking
     * up a client descriptor must finish using it before close runs. */
    while (atomic_load(&file->references) > 1)
        (void)aether_yield();
    if (file->opened && server->ops->close != NULL) {
        file->in_request = true;
        server->ops->close(file->private, file);
        file->in_request = false;
    }
    cdev_file_ready(file, AETHER_CDEV_HANGUP, 0);
    /* A client may close the shared endpoint before the client's CLOSE reaches
     * this worker. Wake every peer after the driver has released the file. */
    for (struct cdev_peer *peer = file->peers; peer != NULL;
         peer = peer->next) {
        if (peer == file->peer)
            (void)reply(file, AETHER_CDEV_CLOSE, AETHER_OK, 0, 0, NULL);
        else
            (void)send_reply(peer->reply, AETHER_CDEV_CLOSE, AETHER_CLOSED, 0,
                             0, 0, NULL);
    }
    /* The stack is in use until exit; the next spawn frees it. */
    struct grave *grave = file->thread ? ucalloc(1, sizeof(*grave)) : NULL;
    ulock_lock(&threads_lock);
    (void)uhashmap_remove(&threads, file->thread_id);
    if (grave != NULL) {
        *grave = (struct grave){graves, file->thread, file->stack};
        graves = grave;
    }
    ulock_unlock(&threads_lock);
    cdev_file_put(file);
    if (!server->ops->start_thread)
        aether_thread_exit(0);
}

static int file_channels(struct cdev_file *file) {
    int64_t handle = aether_queue_create(FILE_QUEUE);
    if (handle < 0)
        return (int)handle;
    file->queue = (aether_handle_t)handle;
    handle = aether_queue_map(file->queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    file->mapping = (const struct aether_queue_header *)(uintptr_t)handle;
    handle = aether_channel_create(file->queue);
    if (handle < 0)
        return (int)handle;
    file->share = (aether_handle_t)handle;
    handle = aether_queue_create(FILE_QUEUE);
    if (handle < 0)
        return (int)handle;
    file->answers = (aether_handle_t)handle;
    handle = aether_queue_map(file->answers, 0, 0);
    if (handle < 0)
        return (int)handle;
    file->answer_mapping =
        (const struct aether_queue_header *)(uintptr_t)handle;
    handle =
        aether_memory_create(page_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    file->status_memory = (aether_handle_t)handle;
    handle = aether_map_any(0, file->status_memory, 0, page_size,
                            AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    file->status = (struct aether_cdev_status *)(uintptr_t)handle;
    return AETHER_OK;
}

static void open_file(struct cdev_server *server,
                      const struct aether_completion *completion,
                      const struct aether_cdev_control *control,
                      aether_handle_t reply_channel) {
    struct cdev_file *file = ucalloc(1, sizeof(*file));
    int result = AETHER_NO_MEMORY;
    if (file == NULL)
        goto finish;
    file->server = server;
    file->cookie = completion->cookie;
    file->minor = (uint32_t)control->arguments[AETHER_CDEV_OPEN_MINOR];
    file->flags = (uint32_t)control->arguments[AETHER_CDEV_OPEN_FLAGS];
    atomic_init(&file->references, 1);
    result = file_channels(file);
    if (result != AETHER_OK)
        goto finish;
    result = add_peer(file, reply_channel, completion->sender_program);
    if (result != AETHER_OK)
        goto finish;
    file->token = next_token();
    ulock_lock(&server->lock);
    file->id = ++server->next_file;
    if (!uhashmap_reserve(&server->files, server->files.count + 1) ||
        !uhashmap_put(&server->files, file->id, file))
        result = AETHER_NO_MEMORY;
    ulock_unlock(&server->lock);
    if (result == AETHER_OK) {
        result = spawn(server, file_main, file, &file->stack, &file->thread);
        if (result != AETHER_OK) {
            ulock_lock(&server->lock);
            (void)uhashmap_remove(&server->files, file->id);
            ulock_unlock(&server->lock);
        }
    }
finish:
    if (result != AETHER_OK) {
        (void)send_reply(reply_channel, AETHER_CDEV_OPEN, result, 0, 0,
                         completion->cookie, NULL);
        if (file == NULL || file->peer == NULL)
            (void)aether_destroy_handle(reply_channel);
        if (file != NULL)
            file_free(file);
    }
}

static void list_nodes(struct cdev_server *server,
                       const struct aether_completion *completion,
                       aether_handle_t reply_channel) {
    struct aether_cdev_node *nodes = NULL;
    size_t count = 0;
    int result = server->ops->nodes != NULL
                     ? server->ops->nodes(server->context, &nodes, &count)
                     : AETHER_NOT_SUPPORTED;
    aether_handle_t memory = 0;
    size_t bytes = count * sizeof(*nodes);
    if (result == AETHER_OK && bytes != 0) {
        int64_t created =
            aether_memory_create((bytes + page_size - 1U) & ~(page_size - 1U),
                                 AETHER_PROT_READ | AETHER_PROT_WRITE);
        result = created < 0 ? (int)created
                             : aether_memory_write((aether_handle_t)created, 0,
                                                   nodes, bytes);
        if (created >= 0)
            memory = (aether_handle_t)created;
    }
    ufree(nodes);
    uint64_t arguments[AETHER_CDEV_SLOTS] = {count};
    (void)send_reply(reply_channel, AETHER_CDEV_NODES, result,
                     result == AETHER_OK ? memory : 0, bytes,
                     completion->cookie, arguments);
    if (memory != 0)
        (void)aether_destroy_handle(memory);
    (void)aether_destroy_handle(reply_channel);
}

static void endpoint_main(void *argument) {
    struct cdev_server *server = argument;
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int result = aether_queue_receive(server->queue, server->mapping,
                                          &completion, &capability);
        if (result == AETHER_BUSY) {
            (void)aether_queue_wait(server->queue, server->mapping,
                                    AETHER_WAIT_FOREVER);
            continue;
        }
        if (result != AETHER_OK)
            fail("cdev: endpoint queue failed");
        struct aether_cdev_control control;
        if (capability == 0 || completion.flags != AETHER_COMPLETION_CHANNEL ||
            aether_cdev_decode(&completion, &control) != AETHER_OK) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (control.operation == AETHER_CDEV_OPEN)
            open_file(server, &completion, &control, capability);
        else if (control.operation == AETHER_CDEV_NODES)
            list_nodes(server, &completion, capability);
        else
            (void)aether_destroy_handle(capability);
    }
}

/* The bus answers on the endpoint queue; nobody else can reach it yet. */
static int await_registration(struct cdev_server *server) {
    uint64_t deadline = deadline_after(REGISTER_NS);
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int result = aether_queue_receive(server->queue, server->mapping,
                                          &completion, &capability);
        if (result == AETHER_BUSY) {
            int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (now >= 0 && (uint64_t)now >= deadline)
                return AETHER_TIMED_OUT;
            (void)aether_queue_wait(server->queue, server->mapping, deadline);
            continue;
        }
        if (result != AETHER_OK)
            return result;
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        struct ambus_control control;
        if (ambus_decode(&completion, &control) == AETHER_OK &&
            control.operation == AMBUS_REGISTER &&
            completion.cookie == REGISTER_COOKIE)
            return control.status;
    }
}

static void major_name(uint32_t major, char name[AMBUS_NAME_SIZE]) {
    static const char prefix[] = AETHER_CDEV_PREFIX;
    size_t at = sizeof(prefix) - 1U;
    memcpy(name, prefix, at);
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + major % 10U);
        major /= 10U;
    } while (major != 0);
    while (count != 0)
        name[at++] = digits[--count];
    name[at] = 0;
}

int cdev_server_start(struct cdev_server **out, aether_handle_t bus,
                      uint32_t major, const struct cdev_ops *ops,
                      void *context) {
    char name[AMBUS_NAME_SIZE];
    major_name(major, name);
    return cdev_server_start_named(out, bus, name, major, ops, context);
}

int cdev_server_start_named(struct cdev_server **out, aether_handle_t bus,
                            const char *name, uint32_t major,
                            const struct cdev_ops *ops, void *context) {
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_FAULT;
    page_size = kernel.page_size;
    struct cdev_server *server = ucalloc(1, sizeof(*server));
    if (server == NULL)
        return AETHER_NO_MEMORY;
    server->ops = ops;
    server->context = context;
    server->major = major;
    ulock_init(&server->lock);
    int64_t handle = aether_queue_create(ENDPOINT_QUEUE);
    int result = (int)handle;
    if (handle >= 0) {
        server->queue = (aether_handle_t)handle;
        handle = aether_queue_map(server->queue, 0, 0);
        result = (int)handle;
    }
    if (handle >= 0) {
        server->mapping = (const struct aether_queue_header *)(uintptr_t)handle;
        handle = aether_channel_create(server->queue);
        result = (int)handle;
    }
    if (handle >= 0) {
        server->channel = (aether_handle_t)handle;
        result = ambus_register(bus, server->channel, name, REGISTER_COOKIE);
    }
    if (result >= 0)
        result = await_registration(server);
    void *stack = NULL;
    if (result >= 0) {
        result = spawn(server, endpoint_main, server, &stack, &server->thread);
    }
    if (result != AETHER_OK) {
        if (server->channel != 0)
            (void)aether_destroy_handle(server->channel);
        if (server->mapping != NULL)
            (void)aether_unmap(0, (uintptr_t)server->mapping,
                               server->mapping->mapping_size);
        if (server->queue != 0)
            (void)aether_destroy_handle(server->queue);
        ufree(server);
        return result;
    }
    ulock_lock(&servers_lock);
    server->next = servers;
    servers = server;
    ulock_unlock(&servers_lock);
    *out = server;
    return AETHER_OK;
}
