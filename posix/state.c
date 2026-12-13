#include "state.h"
#include "cgroupfs.h"
#include "dmabuf.h"
#include "exec.h"
#include "flock.h"
#include "fsclient.h"
#include "pipe.h"
#include "pty.h"
#include "soundclient.h"
#include "control.h"
#include "signal.h"
#include "group.h"
#include "inputclient.h"
#include "limits.h"
#include "credential.h"
#include "terminal.h"
#include "vt.h"
#include "files.h"
#include "nodes.h"
#include "poll-state.h"
#include "pollwatch.h"
#include "vfs.h"
#include <aether/ambus.h>
#include <aether/cdev.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <aether/umalloc.h>

struct posix_file_watch {
    struct posix_file_watch *next;
    struct posix_file_events *source;
    struct posix_poll_state poll;
};

static struct posix_file_watch *
file_watch_open(struct posix_file_events *source) {
    struct posix_file_watch *watch = ucalloc(1, sizeof(*watch));
    if (watch == NULL)
        return NULL;
    watch->source = source;
    watch->poll.events = AETHER_POSIX_POLL_READABLE;
    if (!source->consume_on_poll)
        watch->poll.events |= AETHER_POSIX_POLL_WRITABLE;
    ulock_lock(&source->lock);
    watch->next = source->readers;
    source->readers = watch;
    ulock_unlock(&source->lock);
    return watch;
}

static void file_watch_close(struct posix_file_watch *watch) {
    struct posix_file_events *source = watch->source;
    ulock_lock(&source->lock);
    struct posix_file_watch **link = &source->readers;
    while (*link != watch)
        link = &(*link)->next;
    *link = watch->next;
    ulock_unlock(&source->lock);
    ufree(watch);
}

void posix_file_watch_acknowledge(struct posix_file_watch *watch) {
    struct posix_file_events *source = watch->source;
    if (source->consume_on_poll)
        return;
    ulock_lock(&source->lock);
    uint32_t ready = AETHER_POSIX_POLL_READABLE | AETHER_POSIX_POLL_WRITABLE;
    if (watch->poll.events != ready)
        posix_poll_publish(&watch->poll, ready);
    ulock_unlock(&source->lock);
}

void posix_file_events_notify(struct posix_file_events *source) {
    uint32_t ready = AETHER_POSIX_POLL_READABLE | AETHER_POSIX_POLL_PRIORITY |
                     AETHER_POSIX_POLL_ERROR;
    if (!source->consume_on_poll)
        ready |= AETHER_POSIX_POLL_WRITABLE;
    ulock_lock(&source->lock);
    for (struct posix_file_watch *watch = source->readers; watch != NULL;
         watch = watch->next) {
        if (watch->poll.events != ready)
            posix_poll_publish(&watch->poll, ready);
    }
    ulock_unlock(&source->lock);
}

/* Mount changes are consumed by polling and shared by duplicates of the fd. */
int posix_file_poll_consume(struct posix_process *process,
                            struct aether_posix_control *control) {
    uint64_t fd = control->arguments[0];
    struct posix_description *description =
        fd < AETHER_POSIX_FD_LIMIT ? process->descriptors[fd].description
                                   : NULL;
    if (description == NULL || description->identifier != control->arguments[1])
        return AETHER_BAD_HANDLE;
    struct posix_file_watch *watch = description->file_watch;
    if (watch == NULL || !watch->source->consume_on_poll)
        return AETHER_INVALID;
    ulock_lock(&watch->source->lock);
    control->arguments[0] = watch->poll.events;
    if (watch->poll.events != AETHER_POSIX_POLL_READABLE)
        posix_poll_publish(&watch->poll, AETHER_POSIX_POLL_READABLE);
    ulock_unlock(&watch->source->lock);
    return AETHER_OK;
}

/* How many processes one chunk of the pool holds. */
#define POSIX_PROCESS_CHUNK 4U
struct posix_pidfd_watch {
    struct posix_poll_state poll;
    struct posix_pidfd_watch *next;
    uint32_t pid;
};
static struct ulock pidfd_lock;
static struct posix_pidfd_watch *pidfd_watches;

static void pidfd_publish(uint32_t pid, uint32_t events) {
    ulock_lock(&pidfd_lock);
    for (struct posix_pidfd_watch *watch = pidfd_watches; watch != NULL;
         watch = watch->next)
        if (watch->pid == pid)
            posix_poll_publish(&watch->poll, events);
    ulock_unlock(&pidfd_lock);
}

int posix_pidfd_poll_state(struct posix_process *process,
                           struct aether_posix_control *control,
                           uint32_t page) {
    uint64_t fd = control->arguments[0];
    if (fd >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[fd].description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[fd].description;
    if (description->kind != POSIX_DESCRIPTION_PIDFD)
        return AETHER_NOT_SUPPORTED;
    ulock_lock(&pidfd_lock);
    struct posix_pidfd_watch *watch = description->pidfd_watch;
    if (watch == NULL) {
        watch = umalloc(sizeof(*watch));
        if (watch == NULL) {
            ulock_unlock(&pidfd_lock);
            return AETHER_NO_MEMORY;
        }
        *watch = (struct posix_pidfd_watch){.pid = description->pidfd,
                                            .next = pidfd_watches};
        description->pidfd_watch = watch;
        pidfd_watches = watch;
    }
    ulock_lock(&posix_process_pool.lock);
    struct posix_process *target = posix_find(watch->pid);
    uint32_t events = target == NULL || target->state != AETHER_POSIX_RUNNING
                          ? AETHER_POSIX_POLL_READABLE
                          : 0;
    if (target == NULL)
        events |= AETHER_POSIX_POLL_HANGUP;
    ulock_unlock(&posix_process_pool.lock);
    int result = posix_poll_map(&watch->poll, process, control, page, events);
    ulock_unlock(&pidfd_lock);
    return result;
}

struct session_pool posix_process_pool = {
    .live = NULL,
    .free = NULL,
    .table = NULL,
    .table_capacity = 0,
    .next_id = 0,
    .id_limit = POSIX_PROCESS_LIMIT,
    .element_size = sizeof(struct posix_process),
    .chunk = POSIX_PROCESS_CHUNK,
    /* And the table is made as large as the ids can reach, the first time,
       because this is the one table in the server that is read without a lock:
       the serving loop walks `posix_processes` on every turn, and half a
       thousand pointers is less than one of the processes they point at. */
    .table_ceiling = POSIX_PROCESS_LIMIT,
    .live_count = 0};
/* The requests that are in flight, in a pool rather than on their processes. */
#define POSIX_REQUEST_CHUNK 8U
struct session_pool posix_request_pool = {.live = NULL,
                                          .free = NULL,
                                          .table = NULL,
                                          .table_capacity = 0,
                                          .next_id = 0,
                                          .id_limit = (size_t)-1,
                                          .element_size =
                                              sizeof(struct posix_request),
                                          .chunk = POSIX_REQUEST_CHUNK,
                                          .live_count = 0};
/* The open descriptions that exist, in a pool rather than a table of fixed
 * length. */
#define DESCRIPTION_CHUNK 32U
static struct session_pool descriptions = {.live = NULL,
                                           .free = NULL,
                                           .table = NULL,
                                           .table_capacity = 0,
                                           .next_id = 0,
                                           .id_limit = (size_t)-1,
                                           .element_size =
                                               sizeof(struct posix_description),
                                           .chunk = DESCRIPTION_CHUNK,
                                           .live_count = 0};
static struct ulock async_lock;
static struct posix_description *async_descriptions;

/* PID 1 is held back for the machine's init, which the boot asks for by name
 * rather than being whoever reached this server first. */
/* The two numbers every process and every description is named by. */
static _Atomic uint64_t next_pid = POSIX_INIT_PID + 1;
static _Atomic uint64_t next_description = 1;
/* The numbers given to the descriptors this server makes up out of nothing. */
static _Atomic uint64_t next_synthetic = UINT64_C(1) << 50;
static _Atomic uint64_t next_request = 2;

static uint64_t synthetic_identifier(void) {
    return atomic_fetch_add_explicit(&next_synthetic, 1, memory_order_relaxed);
}

bool posix_sender_matches(struct posix_process *process, uint64_t identifier) {
    if (identifier == 0)
        return false;
    if (process->sender_program == 0) {
        struct aether_program_info info;
        if (process->thread == 0 ||
            aether_program_info(process->thread, &info) != AETHER_OK)
            return false;
        return info.identifier == identifier;
    }
    return process->sender_program == identifier;
}

struct posix_process *posix_find_sender(uint64_t identifier) {
    for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
        struct posix_process *process = posix_processes[index];
        if (process != NULL && process->pid != 0 &&
            process->state == AETHER_POSIX_RUNNING &&
            posix_sender_matches(process, identifier))
            return process;
    }
    return NULL;
}

static void view_begin(struct posix_process *process) {
    ulock_lock(&process->view_lock);
    atomic_fetch_add_explicit(&process->view->sequence, 1,
                              memory_order_acq_rel);
    atomic_thread_fence(memory_order_release);
}

static void view_end(struct posix_process *process) {
    atomic_fetch_add_explicit(&process->view->sequence, 1,
                              memory_order_release);
    ulock_unlock(&process->view_lock);
}

void posix_activate(struct posix_process *process) {
    struct aether_program_info info;
    if (process->sender_program == 0 && process->thread != 0 &&
        aether_program_info(process->thread, &info) == AETHER_OK)
        process->sender_program = info.identifier;
    atomic_store_explicit(&process->dispatchable, true, memory_order_release);
}

/* Name a process after the program it is about to run. */
void posix_name_process(struct posix_process *process, const char *path) {
    const char *name = path != NULL ? path : "";
    for (const char *at = name; *at != 0; ++at)
        if (*at == '/')
            name = at + 1;
    size_t length = strlen(name);
    if (length > POSIX_COMM_LENGTH - 1)
        length = POSIX_COMM_LENGTH - 1;
    memcpy(process->comm, name, length);
    process->comm[length] = 0;
}

/* The part of a name that a mount moving from one place to another leaves
 * pointing at the same file, or null for a name that was not below it and so
 * means what it always did. */
static const char *below(const char *path, const char *from,
                         size_t from_length) {
    size_t length = strlen(path);
    if (length < from_length || memcmp(path, from, from_length) != 0)
        return NULL;
    if (length > from_length && path[from_length] != '/')
        return NULL;
    return path + from_length;
}

/* The same name under its new prefix, written into the array the record it
 * belongs to keeps. */
static bool repath_here(char *path, const char *from, size_t from_length,
                        const char *to, size_t to_length) {
    const char *tail = below(path, from, from_length);
    if (tail == NULL)
        return false;
    size_t tail_length = strlen(tail);
    if (to_length + tail_length >= AETHER_POSIX_PATH_MAX)
        return false;
    /* Made beside the name rather than shifted inside it, because a name that
     * grows would otherwise be written over itself on the way. */
    char moved[AETHER_POSIX_PATH_MAX];
    memcpy(moved, to, to_length);
    memcpy(moved + to_length, tail, tail_length + 1);
    memcpy(path, moved, to_length + tail_length + 1);
    return true;
}

/* And the same name where it is the descriptor's own and not an array: the name
 * a description keeps room for exactly one of, and so is made again rather than
 * written over. */
static bool repath_copied(char **path, const char *from, size_t from_length,
                          const char *to, size_t to_length) {
    if (*path == NULL)
        return false;
    const char *tail = below(*path, from, from_length);
    if (tail == NULL)
        return false;
    size_t tail_length = strlen(tail);
    if (to_length + tail_length + 1 > AETHER_POSIX_PATH_MAX)
        return false;
    char *moved = umalloc(to_length + tail_length + 1);
    if (moved == NULL)
        return false;
    memcpy(moved, to, to_length);
    memcpy(moved + to_length, tail, tail_length + 1);
    ufree(*path);
    *path = moved;
    return true;
}

/* A mount that moved takes what was written down below it with it. */
void posix_repath_processes(const char *from, const char *to) {
    size_t from_length = strlen(from);
    size_t to_length = strlen(to);
    /* Moving a mount onto itself is already true, and moving the root into
     * itself is refused before this is reached. */
    if (from_length <= 1 || to_length == 0)
        return;
    for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
        struct posix_process *process = posix_processes[index];
        if (process == NULL || process->pid == 0)
            continue;
        bool changed = false;
        changed |=
            repath_here(process->executable, from, from_length, to, to_length);
        changed |= repath_here(process->cwd, from, from_length, to, to_length);
        changed |= repath_here(process->root, from, from_length, to, to_length);
        for (unsigned int slot = 0; slot < AETHER_POSIX_FD_LIMIT; ++slot) {
            struct posix_description *description =
                process->descriptors[slot].description;
            if (description != NULL)
                changed |= repath_copied(&description->path, from, from_length,
                                         to, to_length);
        }
        if (changed)
            posix_publish(process);
    }
}

void posix_publish(struct posix_process *process) {
    posix_terminal_changed(process);
    view_begin(process);
    atomic_store_explicit(&process->view->pid, process->pid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->ppid, process->ppid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->parent_pgid, process->parent_pgid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->parent_sid, process->parent_sid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->pgid, process->pgid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->sid, process->sid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->state, process->state,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->umask, posix_umask(process),
                          memory_order_relaxed);
    /* The identity is published for the same reason as `umask`: it is asked
     * constantly and changes almost never. */
    atomic_store_explicit(&process->view->uid, process->uid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->gid, process->gid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->euid, process->euid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->egid, process->egid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->suid, process->suid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->sgid, process->sgid,
                          memory_order_relaxed);
    atomic_store_explicit(&process->view->group_count, process->group_count,
                          memory_order_relaxed);
    for (uint32_t resource = 0; resource < AETHER_POSIX_RLIMIT_COUNT;
         ++resource) {
        atomic_store_explicit(&process->view->rlimit_soft[resource],
                              process->rlimit_soft[resource],
                              memory_order_relaxed);
        atomic_store_explicit(&process->view->rlimit_hard[resource],
                              process->rlimit_hard[resource],
                              memory_order_relaxed);
    }
    view_end(process);
}

uint32_t posix_umask(const struct posix_process *process) {
    return atomic_load_explicit(&process->fs->umask, memory_order_acquire);
}

uint32_t posix_set_umask(struct posix_process *process, uint32_t mask) {
    uint32_t previous = atomic_exchange_explicit(&process->fs->umask, mask,
                                                 memory_order_acq_rel);
    ulock_lock(&posix_process_pool.lock);
    for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
        struct posix_process *member = posix_processes[index];
        if (member != NULL && member->pid != 0 && member->fs == process->fs)
            atomic_store_explicit(&member->view->umask, mask,
                                  memory_order_release);
    }
    ulock_unlock(&posix_process_pool.lock);
    return previous;
}

void posix_fs_share(struct posix_process *process,
                    struct posix_process *parent) {
    ulock_lock(&posix_process_pool.lock);
    struct posix_fs_context *previous = process->fs;
    process->fs = parent->fs;
    process->cwd = process->fs->cwd;
    process->root = process->fs->root;
    atomic_fetch_add_explicit(&process->fs->references, 1,
                              memory_order_relaxed);
    if (atomic_fetch_sub_explicit(&previous->references, 1,
                                  memory_order_acq_rel) == 1)
        ufree(previous);
    atomic_store_explicit(&process->view->umask, posix_umask(process),
                          memory_order_release);
    ulock_unlock(&posix_process_pool.lock);
}

void posix_fs_release(struct posix_process *process) {
    ulock_lock(&posix_process_pool.lock);
    struct posix_fs_context *context = process->fs;
    process->fs = NULL;
    process->cwd = NULL;
    process->root = NULL;
    if (context != NULL && atomic_fetch_sub_explicit(&context->references, 1,
                                                     memory_order_acq_rel) == 1)
        ufree(context);
    ulock_unlock(&posix_process_pool.lock);
}

struct posix_poll_state *
posix_description_poll_source(const struct posix_description *description) {
    if (description == NULL)
        return NULL;
    if (description->file_watch != NULL)
        return &description->file_watch->poll;
    return description->socket != NULL
               ? posix_socket_poll_source(description->socket)
               : NULL;
}

static void publish_descriptor(struct posix_descriptor *descriptor) {
    struct posix_process *process = descriptor->process;
    struct posix_description *description = descriptor->description;
    struct aether_posix_fd_view *view =
        &process->view->descriptors[descriptor->number];
    posix_poll_follow(&descriptor->poll,
                      posix_description_poll_source(description), &view->poll);
    view_begin(process);
    atomic_store_explicit(&view->object,
                          description != NULL ? description->identifier : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&view->offset,
                          description != NULL ? description->offset : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&view->inode,
                          description != NULL ? description->inode : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&view->descriptor_flags, descriptor->flags,
                          memory_order_relaxed);
    atomic_store_explicit(
        &view->status_flags,
        description != NULL
            ? description->status |
                  (description->cdev != 0 ? AETHER_POSIX_CDEV : 0) |
                  (description->kind == POSIX_DESCRIPTION_EVENTFD
                       ? AETHER_POSIX_EVENTFD
                       : 0) |
                  (descriptor->poll != NULL ? AETHER_POSIX_DIRECT_POLL : 0) |
                  (description->file_watch != NULL &&
                           description->file_watch->source->consume_on_poll
                       ? AETHER_POSIX_CONSUMABLE_POLL
                       : 0) |
                  (description->pipe != NULL ? AETHER_POSIX_SHARED_RING : 0) |
                  (description->pipe != NULL && description->socket != NULL &&
                           description->socket->type == POSIX_SOCKET_STREAM
                       ? AETHER_POSIX_STREAM_SOCKET
                       : 0) |
                  (description->kind == POSIX_DESCRIPTION_PIDFD ||
                           description->kind == POSIX_DESCRIPTION_SYNC
                       ? AETHER_POSIX_SHARED_POLL
                       : 0) |
                  (description->socket != NULL &&
                           (description->socket->inet != NULL ||
                            (description->socket->listener != NULL &&
                             description->socket->ops->pending != NULL))
                       ? AETHER_POSIX_SHARED_POLL
                       : 0) |
                  (description->socket != NULL &&
                           description->socket->inbox != NULL &&
                           description->socket->ops->pending == NULL
                       ? AETHER_POSIX_SHARED_INBOX
                       : 0)
            : 0,
        memory_order_relaxed);
    view_end(process);
}

void posix_description_publish(struct posix_description *description) {
    ulock_lock(&descriptions.lock);
    for (struct posix_descriptor *alias = description->aliases; alias != NULL;
         alias = alias->next)
        publish_descriptor(alias);
    ulock_unlock(&descriptions.lock);
}

static void attach_descriptor(struct posix_descriptor *descriptor,
                              struct posix_description *description,
                              uint32_t flags) {
    posix_description_hold(description);
    ulock_lock(&descriptions.lock);
    descriptor->description = description;
    descriptor->flags = flags;
    descriptor->next = description->aliases;
    descriptor->previous = NULL;
    if (description->aliases != NULL)
        description->aliases->previous = descriptor;
    description->aliases = descriptor;
    if (description->kind == POSIX_DESCRIPTION_TERMINAL &&
        description->terminal != NULL)
        posix_terminal_changed(descriptor->process);
    publish_descriptor(descriptor);
    ulock_unlock(&descriptions.lock);
}

struct posix_process *posix_find(uint32_t pid) {
    if (pid == 0)
        return NULL;
    for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
        struct posix_process *process = posix_processes[index];
        /* A collected child can retain its storage until its worker ends. */
        if (process != NULL && process->pid == pid && !process->reap_pending &&
            process->state != AETHER_POSIX_REAPED)
            return process;
    }
    return NULL;
}

struct posix_process *posix_create(struct posix_process *parent, uint32_t pid,
                                   int *error) {
    *error = AETHER_LIMIT;
    if (pid != 0 && posix_find(pid) != NULL) {
        *error = AETHER_EXISTS;
        return NULL;
    }
    if (pid == 0 &&
        atomic_load_explicit(&next_pid, memory_order_relaxed) > INT32_MAX)
        return NULL;
    struct aether_kernel_info info;
    *error = AETHER_INVALID;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return NULL;
    size_t size = (sizeof(struct aether_posix_view) + info.page_size - 1U) &
                  ~((size_t)info.page_size - 1U);
    if (size > POSIX_MAPPING_STRIDE)
        return NULL;
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0) {
        *error = (int)memory;
        return NULL;
    }
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        *error = (int)address;
        return NULL;
    }
    struct posix_fs_context *fs = umalloc(sizeof(*fs));
    if (fs == NULL) {
        (void)aether_unmap(0, (uintptr_t)address, size);
        (void)aether_destroy_handle((uint64_t)memory);
        *error = AETHER_NO_MEMORY;
        return NULL;
    }
    atomic_init(&fs->references, 1);
    atomic_init(&fs->umask, parent != NULL ? posix_umask(parent) : 022);
    const char *cwd = parent != NULL ? parent->cwd : "/";
    memcpy(fs->cwd, cwd, strlen(cwd) + 1);
    const char *root = parent != NULL ? parent->root : "/";
    memcpy(fs->root, root, strlen(root) + 1);
    /* The room is taken last, once nothing that can fail is left to do, so a
     * process that was never built does not leave its slot held. */
    size_t slot = 0;
    struct posix_process *process =
        session_pool_acquire(&posix_process_pool, &slot);
    if (process == NULL) {
        ufree(fs);
        (void)aether_unmap(0, (uintptr_t)address, size);
        (void)aether_destroy_handle((uint64_t)memory);
        *error = AETHER_LIMIT;
        return NULL;
    }
    *error = AETHER_OK;
    /* The pool cleared the record. Its live-list links may already be changing
     * as other workers create processes. */
    process->slot = (uint32_t)slot;
    process->view = (void *)(uintptr_t)address;
    process->view_memory = (uint64_t)memory;
    process->view_size = size;
    process->fs = fs;
    process->cwd = fs->cwd;
    process->root = fs->root;
    process->pid = pid != 0 ? pid
                            : (uint32_t)atomic_fetch_add_explicit(
                                  &next_pid, 1, memory_order_relaxed);
    process->ppid = parent != NULL ? parent->pid : 0;
    process->state = AETHER_POSIX_RUNNING;
    process->start_ticks =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) / UINT64_C(10000000);
    process->connected = parent == NULL;
    posix_cgroupfs_inherit(process, parent);
    process->pgid = parent != NULL ? parent->pgid : process->pid;
    process->parent_pgid = parent != NULL ? parent->pgid : 0;
    process->sid = parent != NULL ? parent->sid : process->pid;
    process->parent_sid = parent != NULL ? parent->sid : 0;
    process->dumpable = parent != NULL ? parent->dumpable : 1;
    process->terminal = parent != NULL ? parent->terminal : NULL;
    process->pty = parent != NULL ? parent->pty : NULL;
    /* Who a process is is carried the same way and for the same reason: a fork
     * makes another copy of a program rather than another program, and an
     * identity a fork could change would be one a privilege could be gained or
     * lost by cloning. */
    if (parent != NULL)
        posix_credential_inherit(process, parent);
    else
        posix_credential_root(process);
    /* What a process may use comes from the process it was made by, and the
     * first process is made by nobody and starts with what the system will give
     * it. */
    if (parent != NULL)
        posix_rlimit_inherit(process, parent);
    else
        posix_rlimit_reset(process);
    /* The same for what a process said about being scored when memory runs
     * short: what a process chose for itself is part of what it is, so a fork
     * carries it and a process made by nobody begins at zero -- which is where
     * Linux begins one too. */
    atomic_init(&process->oom_score_adjust,
                parent != NULL ? atomic_load_explicit(&parent->oom_score_adjust,
                                                      memory_order_relaxed)
                               : 0);
    process->oom_score_adjust_min =
        parent != NULL ? parent->oom_score_adjust_min : 0;
    /* And the name, which a fork carries the same way and for the same reason.
     */
    if (parent != NULL)
        memcpy(process->comm, parent->comm, sizeof(process->comm));
    if (parent != NULL)
        memcpy(process->executable, parent->executable,
               sizeof(process->executable));
    process->view->version = AETHER_POSIX_VERSION;
    process->view->fd_limit = AETHER_POSIX_FD_LIMIT;
    atomic_store_explicit(&process->view->umask, posix_umask(process),
                          memory_order_relaxed);
    for (unsigned int index = 0; index < AETHER_POSIX_FD_LIMIT; ++index) {
        struct posix_descriptor *descriptor = &process->descriptors[index];
        descriptor->process = process;
        descriptor->number = index;
        if (parent != NULL && parent->descriptors[index].description != NULL)
            attach_descriptor(descriptor,
                              parent->descriptors[index].description,
                              parent->descriptors[index].flags);
    }
    posix_publish(process);
    *error = AETHER_OK;
    return process;
}

/* A description of a file is one of the things holding that file in existence.
 */
static void description_hold(struct posix_description *description) {
    (void)posix_nodes_hold(description->inode);
}

/* A description is let go when nothing names it any more: no descriptor points
 * at it, and no message that has been sent is still holding it. */
static void description_release(struct posix_description *description) {
    posix_soundclient_close(description->identifier);
    ulock_lock(&async_lock);
    struct posix_description **async_link = &async_descriptions;
    while (*async_link != NULL && *async_link != description)
        async_link = &(*async_link)->async_next;
    if (*async_link != NULL)
        *async_link = description->async_next;
    ulock_unlock(&async_lock);
    description->identifier = 0;
    if (description->pidfd_watch != NULL) {
        ulock_lock(&pidfd_lock);
        struct posix_pidfd_watch *watch = description->pidfd_watch;
        struct posix_pidfd_watch **link = &pidfd_watches;
        while (*link != watch)
            link = &(*link)->next;
        *link = watch->next;
        posix_poll_dispose(&watch->poll);
        ufree(watch);
        ulock_unlock(&pidfd_lock);
    }
    /* A lock belongs to the open file description, so what the description held
     * is given up here, while it is still this description: an entry left
     * behind would be a lock on a file that nothing holds and no one will ever
     * unlock -- and it would be a lock the next open of that file would be told
     * it cannot have. */
    posix_flock_forget(description);
    posix_record_forget(NULL, description);
    if (description->socket != NULL) {
        posix_socket_close(description->socket);
        ufree(description->socket);
    }
    if ((description->status & AETHER_POSIX_PATH) != 0)
        posix_socket_path_put(description->socket_path);
    if (description->pipe != NULL)
        posix_pipe_close(description->pipe);
    /* An end of a pty is let go here for the same reason and before the same
     * things as a stream: the pair counts its ends, and the other end has to
     * learn that this one has gone while there is still a pair to tell. */
    posix_pty_close(description);
    if (description->channel != 0)
        (void)aether_destroy_handle(description->channel);
    if (description->cdev != 0) {
        (void)aether_channel_close(description->cdev);
        (void)aether_destroy_handle(description->cdev);
    }
    if (description->kind == POSIX_DESCRIPTION_SYNC)
        (void)aether_destroy_handle(description->sync_memory);
    if (description->kind == POSIX_DESCRIPTION_EVENTFD)
        (void)aether_destroy_handle(description->eventfd_memory);
    /* The memory object a memfd stands for goes with the last descriptor of it,
     * unless a program was handed the object itself -- in which case that
     * program's own handle is what keeps it alive, and this one is only ever a
     * reference to the same memory. */
    if (description->kind == POSIX_DESCRIPTION_MEMFD &&
        atomic_fetch_sub_explicit(&description->memfd->references, 1,
                                  memory_order_acq_rel) == 1) {
        posix_dmabuf_release(description->memfd->lease);
        (void)aether_destroy_handle(description->memfd->memory);
        ufree(description->memfd);
    }
    /* The file goes last, once nothing about the description is still to be
     * read: this is the holding that an unlinked file was waiting for, and what
     * it gives up may be the file itself. */
    if (description->file)
        posix_nodes_release(description->inode);
    if (description->file_watch != NULL)
        file_watch_close(description->file_watch);
    /* The filesystem this file was opened in is let go after the file itself: a
     * release reaches the filesystem it is in, and a mount given back before
     * that is a mount that filesystem was found in no longer there. */
    posix_vfs_release_owner(description->filesystem_hold);
    if (description->initramfs)
        posix_initramfs_drop();
    ufree(description->path);
    session_pool_release(&descriptions, description);
}

void posix_description_hold(struct posix_description *description) {
    atomic_fetch_add_explicit(&description->references, 1,
                              memory_order_relaxed);
}

void posix_description_put(struct posix_description *description) {
    if (atomic_fetch_sub_explicit(&description->references, 1,
                                  memory_order_acq_rel) == 1)
        description_release(description);
}

int posix_close_fd(struct posix_process *process, uint32_t number) {
    if (number >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[number].description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_descriptor *descriptor = &process->descriptors[number];
    struct posix_description *description = descriptor->description;
    posix_record_forget(process, description);
    ulock_lock(&descriptions.lock);
    if (descriptor->previous != NULL)
        descriptor->previous->next = descriptor->next;
    else
        description->aliases = descriptor->next;
    if (descriptor->next != NULL)
        descriptor->next->previous = descriptor->previous;
    posix_poll_unfollow(descriptor->poll);
    *descriptor =
        (struct posix_descriptor){.process = process, .number = number};
    if (description->kind == POSIX_DESCRIPTION_TERMINAL &&
        description->terminal != NULL)
        posix_terminal_changed(process);
    publish_descriptor(descriptor);
    ulock_unlock(&descriptions.lock);
    /* A watch that is following a descriptor that has gone is following
     * nothing: the member is dropped rather than left to say something about a
     * descriptor number that means something else now. */
    posix_poll_watch_forget(process, number);
    posix_description_put(description);
    return AETHER_OK;
}

void posix_close_exec(struct posix_process *process) {
    for (uint32_t descriptor = 0; descriptor < AETHER_POSIX_FD_LIMIT;
         ++descriptor)
        if ((process->descriptors[descriptor].flags &
             AETHER_POSIX_FD_CLOEXEC) != 0)
            (void)posix_close_fd(process, descriptor);
}

struct posix_request *
posix_request_begin(struct posix_process *process,
                    const struct aether_completion *completion,
                    aether_handle_t capability) {
    size_t id = 0;
    struct posix_request *request =
        session_pool_acquire(&posix_request_pool, &id);
    if (request == NULL)
        return NULL;
    request->process = process;
    request->completion = *completion;
    request->capability = capability;
    request->identifier =
        atomic_fetch_add_explicit(&next_request, 1, memory_order_relaxed);
    request->queued = true;
    /* The cookie is written into the answer at the moment the request is taken
     * rather than when it is answered, because the answer may be built by
     * something that is not the dispatcher -- a waiting `exec` finishing, a
     * `WAIT` whose child has changed, a fork that came up -- and all of those
     * reach the request by the cookie alone. */
    request->response.cookie = completion->cookie;
    return request;
}

void posix_request_end(struct posix_request *request) {
    struct posix_process *process = request->process;
    /* A request this process left parked is a hold on the one client every file
     * request shares, and a request that ends before it is answered is one
     * nobody is going to run again: the hold has to go with it, or every other
     * request on the machine waits behind a request that is over. */
    if (request->file_waiting || request->file_deferred)
        posix_fsclient_release(request->identifier);
    if (request->mount_waiting)
        posix_fsclient_release(request->identifier);
    posix_socket_connect_release(request);
    posix_files_release_window(request);
    if (request->capability != 0)
        (void)aether_destroy_handle(request->capability);
    if (request->response_owned != 0)
        (void)aether_destroy_handle(request->response_owned);
    if (process != NULL && process->request == request)
        process->request = NULL;
    /* A request that ends while it is still parked, or still waiting to be
     * sent, is one the counts on the process were raised for and that nothing
     * will lower: the record goes back to the pool zeroed, so the raise has to
     * be undone here or the process is one the server never asks again. */
    posix_request_park(request, false);
    posix_request_respond(request, false);
    session_pool_release(&posix_request_pool, request);
}

struct posix_request *posix_request_scan(
    bool (*accept)(const struct posix_request *request, const void *context),
    const void *context) {
    struct posix_request *found = NULL;
    ulock_lock(&posix_request_pool.lock);
    for (struct session_link *link = posix_request_pool.live; link != NULL;
         link = link->next) {
        struct posix_request *request = (struct posix_request *)link;
        if (accept(request, context)) {
            found = request;
            break;
        }
    }
    ulock_unlock(&posix_request_pool.lock);
    return found;
}

struct posix_request *posix_request_find(struct posix_process *process,
                                         uint64_t cookie) {
    struct posix_request *found = NULL;
    ulock_lock(&posix_request_pool.lock);
    for (struct session_link *link = posix_request_pool.live; link != NULL;
         link = link->next) {
        struct posix_request *request = (struct posix_request *)link;
        if (request->process == process &&
            request->completion.cookie == cookie) {
            found = request;
            break;
        }
    }
    ulock_unlock(&posix_request_pool.lock);
    return found;
}

/* A request this process has in flight, whichever one it is: what `abandon`
 * wants is every one of them, and it takes them one per turn of its loop. */
static bool abandoned_request(const struct posix_request *request,
                              const void *context) {
    return request->process == context;
}

void posix_request_abandon(struct posix_process *process) {
    /* One at a time and the search started over each time, because what ends
     * the request is what takes it off the list the search walks: holding the
     * lock across the ending would be the ending taking the lock again. */
    for (;;) {
        struct posix_request *found =
            posix_request_scan(abandoned_request, process);
        if (found == NULL)
            return;
        posix_request_end(found);
    }
}

static bool reap_owned(struct posix_process *process) {
    struct posix_group_snapshot snapshot;
    posix_groups_snapshot(&snapshot);
    /* Everything this process still has in flight goes with it: the answers
     * have nobody to go to, and the holds they carry -- on the filesystem
     * client, on a window into the client's own memory -- have to be let go of
     * here or they are held until the machine stops. */
    posix_request_abandon(process);
    posix_terminal_exit(process);
    posix_vt_exit(process);
    posix_signal_close(process);
    posix_control_close(process);
    posix_clone_discard(process);
    posix_exec_discard(process);
    posix_poll_watch_close(process);
    process->state = AETHER_POSIX_REAPED;
    pidfd_publish(process->pid,
                  AETHER_POSIX_POLL_READABLE | AETHER_POSIX_POLL_HANGUP);
    posix_publish(process);
    for (unsigned int index = 0; index < AETHER_POSIX_FD_LIMIT; ++index)
        (void)posix_close_fd(process, index);
    if (process->thread != 0) {
        /* A program the server started is ended here -- it is the server's, and
         * a record that went while the program still ran would leave a thread
         * nothing is watching. */
        if (!process->connected)
            (void)aether_stop_program(process->thread, 0);
        (void)aether_destroy_handle(process->thread);
    }
    if (process->queue_mapping != 0) {
        const struct aether_queue_header *header =
            (void *)process->queue_mapping;
        (void)aether_unmap(0, process->queue_mapping, header->mapping_size);
    }
    if (process->queue != 0) {
        (void)aether_queue_unwatch(posix_watcher, process->queue);
        (void)aether_destroy_handle(process->queue);
    }
    if (process->channel != 0)
        (void)aether_destroy_handle(process->channel);
    if (process->reply != 0)
        (void)aether_destroy_handle(process->reply);
    (void)aether_unmap(0, (uintptr_t)process->view, process->view_size);
    (void)aether_destroy_handle(process->view_memory);
    posix_fs_release(process);
    session_pool_release(&posix_process_pool, process);
    posix_groups_changed(&snapshot);
    return true;
}

static bool exit_owned(struct posix_process *process, uint32_t status,
                       bool reap) {
    struct posix_group_snapshot snapshot;
    posix_groups_snapshot(&snapshot);
    posix_terminal_exit(process);
    /* A program that dies owning the screen gives it back, which is what keeps
     * a compositor that crashed from leaving the machine showing a buffer
     * nothing is drawing to. */
    posix_vt_exit(process);
    posix_signal_close(process);
    posix_control_close(process);
    posix_clone_discard(process);
    posix_exec_discard(process);
    /* A process that has stopped running has no watches either: nobody is
     * going to ask about them, and the memory they are answered in would be
     * held for nothing. */
    posix_poll_watch_close(process);
    process->state = AETHER_POSIX_ZOMBIE;
    pidfd_publish(process->pid, AETHER_POSIX_POLL_READABLE);
    process->wait_status = status;
    /* A process that has stopped running has no more requests: the answer to
     * the call that exited it has been sent already, and everything else it
     * left parked is a question no one is coming back for. */
    posix_request_abandon(process);
    for (unsigned int index = 0; index < AETHER_POSIX_FD_LIMIT; ++index)
        (void)posix_close_fd(process, index);
    posix_publish(process);
    struct posix_process *adopter = posix_find(1);
    if (adopter == process ||
        (adopter != NULL && adopter->state != AETHER_POSIX_RUNNING))
        adopter = NULL;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *child = posix_processes[index];
        if (child == NULL || child->pid == 0 || child->ppid != process->pid)
            continue;
        /* Told before it is given away: the signal is about *this* process, and
         * a child that has already been adopted by another one is a child whose
         * parent has changed. */
        posix_signal_parent_died(child);
        child->ppid = adopter != NULL ? adopter->pid : 0;
        child->parent_pgid = adopter != NULL ? adopter->pgid : 0;
        child->parent_sid = adopter != NULL ? adopter->sid : 0;
        posix_publish(child);
    }
    posix_groups_changed(&snapshot);
    reap = posix_signal_child(process, false) || reap;
    ulock_lock(&posix_process_pool.lock);
    reap = reap || process->reap_pending;
    if (!reap) {
        process->exit_pending = false;
        process->tearing_down = false;
    }
    ulock_unlock(&posix_process_pool.lock);
    return reap ? reap_owned(process) : false;
}

bool posix_reap(struct posix_process *process) {
    ulock_lock(&posix_process_pool.lock);
    if (process->pid == 0) {
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    if (process->working != 0 || process->tearing_down) {
        process->reap_pending = true;
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    process->tearing_down = true;
    ulock_unlock(&posix_process_pool.lock);
    return reap_owned(process);
}

bool posix_exit(struct posix_process *process, uint32_t status) {
    ulock_lock(&posix_process_pool.lock);
    if (process->pid == 0 || process->state != AETHER_POSIX_RUNNING) {
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    if (process->working != 0 || process->tearing_down) {
        process->exit_pending = true;
        process->exit_status = status;
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    process->tearing_down = true;
    ulock_unlock(&posix_process_pool.lock);
    return exit_owned(process, status, false);
}

void posix_finish(struct posix_process *process) {
    ulock_lock(&posix_process_pool.lock);
    bool last = atomic_fetch_sub_explicit(&process->working, 1,
                                          memory_order_release) == 1;
    bool exiting = last && process->exit_pending;
    bool reaping = last && process->reap_pending;
    uint32_t status = process->exit_status;
    if (exiting || reaping)
        process->tearing_down = true;
    ulock_unlock(&posix_process_pool.lock);
    if (exiting)
        (void)exit_owned(process, status, reaping);
    else if (reaping)
        (void)reap_owned(process);
}

static int install_description(struct posix_process *process, uint32_t minimum,
                               const struct posix_description *initial,
                               uint32_t flags) {
    uint32_t status = initial->status;
    bool socket_path = status == AETHER_POSIX_PATH &&
                       initial->kind == POSIX_DESCRIPTION_FILE &&
                       (initial->entry.mode & 0170000U) == 0140000U;
    if (minimum >= AETHER_POSIX_FD_LIMIT ||
        (flags & ~AETHER_POSIX_FD_CLOEXEC) != 0 ||
        (!socket_path &&
         ((status &
           ~(AETHER_POSIX_READ | AETHER_POSIX_WRITE | AETHER_POSIX_APPEND |
             AETHER_POSIX_NONBLOCK | AETHER_POSIX_DATAGRAM |
             AETHER_POSIX_MESSAGE | AETHER_POSIX_DSYNC | AETHER_POSIX_SYNC |
             AETHER_POSIX_EVENTFD)) != 0 ||
          (status & (AETHER_POSIX_READ | AETHER_POSIX_WRITE)) == 0)))
        return AETHER_INVALID;
    while (minimum < AETHER_POSIX_FD_LIMIT &&
           process->descriptors[minimum].description != NULL)
        ++minimum;
    if (minimum == AETHER_POSIX_FD_LIMIT ||
        atomic_load_explicit(&next_description, memory_order_relaxed) ==
            UINT64_MAX)
        return AETHER_LIMIT;
    size_t slot = 0;
    ulock_lock(&descriptions.lock);
    struct posix_description *description =
        session_pool_acquire_locked(&descriptions, &slot);
    if (description == NULL) {
        ulock_unlock(&descriptions.lock);
        return AETHER_LIMIT;
    }
    /* The link the pool put in is the pool's, so it is put back over the copy
     * rather than being written over by it. */
    struct session_link link = description->link;
    *description = *initial;
    description->link = link;
    /* An event device is read from where the reader is rather than from where
     * the file is, and where a reader that has just opened one is, is nowhere
     * yet. */
    description->input_position = POSIX_INPUT_POSITION_NEW;
    description->identifier =
        atomic_fetch_add_explicit(&next_description, 1, memory_order_relaxed);
    ulock_unlock(&descriptions.lock);
    attach_descriptor(&process->descriptors[minimum], description, flags);
    return (int)minimum;
}

/* How many descriptors a process could still be given. */
unsigned int posix_descriptor_room(const struct posix_process *process) {
    unsigned int free = 0;
    for (uint32_t index = 0; index < AETHER_POSIX_FD_LIMIT; ++index)
        if (process->descriptors[index].description == NULL)
            ++free;
    return free;
}

/* A descriptor for a description that already exists, which is what receiving a
 * passed descriptor is: the sender's open file, in this process's table, under
 * a number of its own. */
int posix_attach_description(struct posix_process *process, uint32_t minimum,
                             struct posix_description *description,
                             uint32_t flags) {
    if (description == NULL || description->identifier == 0)
        return AETHER_BAD_HANDLE;
    if ((flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    while (minimum < AETHER_POSIX_FD_LIMIT &&
           process->descriptors[minimum].description != NULL)
        ++minimum;
    if (minimum == AETHER_POSIX_FD_LIMIT)
        return AETHER_LIMIT;
    attach_descriptor(&process->descriptors[minimum], description, flags);
    return (int)minimum;
}

int posix_install(struct posix_process *process, uint32_t minimum,
                  aether_handle_t channel, uint64_t inode, uint32_t status,
                  uint32_t flags) {
    int64_t copy = aether_duplicate_handle(channel, 0, AMBUS_CHANNEL_RIGHTS);
    if (copy < 0)
        return (int)copy;
    const struct posix_description initial = {.channel = (uint64_t)copy,
                                              .inode = inode,
                                              .status = status,
                                              .kind = POSIX_DESCRIPTION_DEVICE};
    int result = install_description(process, minimum, &initial, flags);
    if (result < 0)
        (void)aether_destroy_handle((uint64_t)copy);
    return result;
}

/* Whether an open may write is the filesystem's answer, not this one's: the
 * callers that open for write have already asked the filesystem the entry came
 * from. */
int posix_install_file(struct posix_process *process,
                       const struct aether_archive_entry *entry,
                       uint32_t status, uint32_t flags, const char *path) {
    struct posix_description initial = {.file = true,
                                        .entry = *entry,
                                        .inode = entry->identifier,
                                        .status = status,
                                        .kind = POSIX_DESCRIPTION_FILE};
    char *copied = NULL;
    if (path != NULL) {
        size_t length = strlen(path);
        copied = umalloc(length + 1);
        if (copied == NULL)
            return AETHER_LIMIT;
        memcpy(copied, path, length + 1);
        initial.path = copied;
    }
    if ((status & AETHER_POSIX_PATH) != 0 &&
        (entry->mode & 0170000U) == 0140000U)
        initial.socket_path = posix_socket_path_hold(entry->identifier);
    int result = install_description(process, 0, &initial, flags);
    if (result < 0) {
        if ((status & AETHER_POSIX_PATH) != 0)
            posix_socket_path_put(initial.socket_path);
        ufree(copied);
        return result;
    }
    struct posix_description *description =
        process->descriptors[result].description;
    description_hold(description);
    /* Where the file's bytes are is settled here, while the path that found
     * them is still resolvable, and held with the description: a read of an
     * open file is a read of that file even after the mount it was opened in
     * has been moved out of the table. */
    if (path != NULL)
        description->filesystem =
            posix_vfs_driver_hold(path, &description->filesystem_context,
                                  &description->filesystem_hold);
    else if (description->entry.data == NULL)
        description->filesystem = posix_vfs_owner_hold(
            description->entry.identifier, &description->filesystem_context,
            &description->filesystem_hold);
    if (description->filesystem != NULL &&
        description->filesystem->events != NULL) {
        struct posix_file_events *events = description->filesystem->events(
            description->filesystem_context, description->inode);
        if (events != NULL) {
            description->file_watch = file_watch_open(events);
            if (description->file_watch == NULL) {
                (void)posix_close_fd(process, (uint32_t)result);
                return AETHER_LIMIT;
            }
            posix_description_publish(description);
        }
    }
    /* A file of the initramfs is read out of the memory the image is mapped in,
     * and the root moving gives that memory up: this description is what keeps
     * it, for as long as it reads the file. */
    if (posix_vfs_image_of(description->entry.data)) {
        description->initramfs = true;
        posix_initramfs_hold();
    }
    return result;
}

/* A device whose bytes the server is what reaches. */
int posix_install_device(struct posix_process *process,
                         const struct aether_archive_entry *entry,
                         uint32_t status, uint32_t flags) {
    const struct posix_description initial = {.file = true,
                                              .entry = *entry,
                                              .inode = entry->identifier,
                                              .status = status,
                                              .kind = POSIX_DESCRIPTION_DEVICE};
    int result = install_description(process, 0, &initial, flags);
    if (result >= 0) {
        struct posix_description *description =
            process->descriptors[result].description;
        description_hold(description);
        /* An event device is read from where the reader is rather than from
         * where the file is, so the reader has to have somewhere to be from the
         * moment it can be read at all -- and that moment is this one. */
        (void)posix_inputclient_position(entry->device,
                                         &description->input_position);
    }
    return result;
}

void posix_advance(struct posix_description *description, uint64_t offset) {
    description->offset = offset;
    posix_description_publish(description);
}

int posix_fd_cdev(struct posix_process *process, uint64_t descriptor,
                  uint64_t object, aether_handle_t capability) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->identifier != object)
        return AETHER_BAD_HANDLE;
    if (description->kind != POSIX_DESCRIPTION_DEVICE ||
        (description->entry.mode & 0170000U) != 0020000U ||
        (description->status & AETHER_POSIX_PATH) != 0)
        return AETHER_WRONG_TYPE;

    ulock_lock(&descriptions.lock);
    int result;
    if (capability != 0) {
        result = description->cdev != 0
                     ? AETHER_EXISTS
                     : aether_cdev_send(capability, AETHER_CDEV_BIND, AETHER_OK,
                                        0, 0, 0, NULL);
        if (result == AETHER_OK) {
            description->cdev = capability;
            process->request->capability = 0;
            for (struct posix_descriptor *alias = description->aliases;
                 alias != NULL; alias = alias->next)
                publish_descriptor(alias);
        }
    } else if (description->cdev != 0) {
        int64_t copy = aether_duplicate_handle(
            description->cdev, 0, AETHER_RIGHT_WRITE | AETHER_RIGHT_TRANSFER);
        result = copy < 0 ? (int)copy : AETHER_OK;
        if (result == AETHER_OK) {
            process->request->response_owned =
                process->request->response.capability = (aether_handle_t)copy;
            process->request->response.rights = AETHER_RIGHT_WRITE;
        }
    } else {
        result = AETHER_NOT_FOUND;
    }
    ulock_unlock(&descriptions.lock);
    return result;
}

int posix_install_character(struct posix_process *process,
                            const struct aether_archive_entry *entry,
                            aether_handle_t channel, uint32_t status,
                            uint32_t flags) {
    if ((entry->mode & 0170000U) != 0020000U)
        return AETHER_INVALID;
    int result =
        posix_install(process, 0, channel, entry->identifier, status, flags);
    if (result >= 0) {
        struct posix_description *description =
            process->descriptors[result].description;
        description->file = true;
        description->entry = *entry;
        description_hold(description);
    }
    return result;
}

int posix_install_pipe(struct posix_process *process,
                       struct posix_pipe_end *end, uint64_t inode,
                       uint32_t mode, uint32_t status, uint32_t flags,
                       const struct posix_socket *shape) {
    uint32_t access = 0;
    if (end->reads != NULL)
        access |= AETHER_POSIX_READ;
    if (end->writes != NULL)
        access |= AETHER_POSIX_WRITE;
    /* What kind of socket this is goes into the status the client is shown,
     * because it is the one thing about a socket that changes what a write
     * means and the client is what decides which path a write takes -- see
     * `AETHER_POSIX_DATAGRAM`. */
    if (shape != NULL && shape->type == POSIX_SOCKET_DGRAM)
        status |= AETHER_POSIX_DATAGRAM;
    /* And that it is a ring at all, which is the same kind of fact about the
     * description and travels the same way: a pipe end and a socket end are
     * both messages, and the client moves neither of them as a file. */
    status |= AETHER_POSIX_MESSAGE;
    struct posix_socket *socket =
        shape != NULL ? posix_socket_alloc(shape) : NULL;
    if (shape != NULL && socket == NULL)
        return AETHER_NO_MEMORY;
    int result =
        posix_install(process, 0, end->channel, inode, status | access, flags);
    if (result >= 0) {
        struct posix_description *description =
            process->descriptors[result].description;
        description->file = true;
        description->pipe = end;
        description->kind =
            socket != NULL ? POSIX_DESCRIPTION_SOCKET : POSIX_DESCRIPTION_PIPE;
        description->socket = socket;
        struct posix_owner owner = posix_credential_owner(process);
        description->entry = (struct aether_archive_entry){.mode = mode,
                                                           .uid = owner.uid,
                                                           .gid = owner.gid,
                                                           .links = 1,
                                                           .identifier = inode};
        if (shape != NULL)
            posix_pipe_socket_options(end, shape->options);
        description_hold(description);
        /* The pipe and socket are attached after install_description publishes
           the initial view. Republish now so clients can use the shared ring
           readiness path immediately instead of falling back to POLL_FD. */
        posix_description_publish(description);
    } else if (socket != NULL) {
        posix_socket_free(socket);
    }
    return result;
}

int posix_reopen_pipe(struct posix_process *process,
                      const struct posix_description *source, uint32_t status,
                      uint32_t flags) {
    const uint32_t access = AETHER_POSIX_READ | AETHER_POSIX_WRITE;
    if ((status & access) != (source->status & access))
        return AETHER_POSIX_ACCESS;
    int64_t channel =
        aether_duplicate_handle(source->channel, 0, AMBUS_CHANNEL_RIGHTS);
    if (channel < 0)
        return (int)channel;
    const struct posix_description initial = {
        .file = true,
        .entry = source->entry,
        .inode = source->inode,
        .status = status | AETHER_POSIX_MESSAGE,
        .kind = POSIX_DESCRIPTION_PIPE,
        .pipe = source->pipe,
        .channel = (aether_handle_t)channel,
    };
    posix_pipe_hold(source->pipe);
    int result = install_description(process, 0, &initial, flags);
    if (result >= 0) {
        description_hold(process->descriptors[result].description);
    } else {
        posix_pipe_close(source->pipe);
        (void)aether_destroy_handle((aether_handle_t)channel);
    }
    return result;
}

/* A descriptor that stands for a memory object rather than for a file. */
int posix_install_memfd(struct posix_process *process, aether_handle_t memory,
                        uint64_t capacity, uint64_t length, uint32_t status,
                        uint32_t flags, struct posix_dmabuf *lease) {
    struct posix_memfd *file = umalloc(sizeof(*file));
    if (file == NULL)
        return AETHER_NO_MEMORY;
    *file = (struct posix_memfd){.references = 1,
                                 .memory = memory,
                                 .lease = lease,
                                 .capacity = capacity,
                                 .length = length};
    const uint64_t identifier = synthetic_identifier();
    const struct posix_description initial = {
        .file = true,
        .entry = {.mode = 0100600U,
                  .uid = process->euid,
                  .gid = process->egid,
                  .links = 1,
                  .size = length,
                  .identifier = identifier},
        .inode = identifier,
        .status = status,
        .kind = POSIX_DESCRIPTION_MEMFD,
        .memfd = file};
    int result = install_description(process, 0, &initial, flags);
    if (result < 0)
        ufree(file);
    return result;
}

int posix_reopen_memfd(struct posix_process *process,
                       const struct posix_description *source, uint32_t status,
                       uint32_t flags) {
    struct posix_description initial = {.file = true,
                                        .entry = source->entry,
                                        .inode = source->inode,
                                        .status = status,
                                        .kind = POSIX_DESCRIPTION_MEMFD,
                                        .memfd = source->memfd};
    initial.entry.size = source->memfd->length;
    atomic_fetch_add_explicit(&source->memfd->references, 1,
                              memory_order_relaxed);
    int result = install_description(process, 0, &initial, flags);
    if (result < 0)
        atomic_fetch_sub_explicit(&source->memfd->references, 1,
                                  memory_order_relaxed);
    return result;
}

/* A descriptor that stands for a process rather than for a file. */
int posix_install_pidfd(struct posix_process *process, uint32_t pid,
                        uint32_t status, uint32_t flags) {
    const uint64_t identifier = synthetic_identifier();
    const struct posix_description initial = {
        .file = true,
        .entry = {.mode = 0020600U,
                  .links = 1,
                  .identifier = identifier,
                  .device = POSIX_DEVICE_PIDFD},
        .inode = identifier,
        .status = status,
        .kind = POSIX_DESCRIPTION_PIDFD,
        .pidfd = pid};
    return install_description(process, 0, &initial, flags);
}

int posix_eventfd_create(struct posix_process *process,
                         struct aether_posix_control *control, uint32_t page) {
    uint64_t count = control->arguments[0], flags = control->arguments[1];
    /* Linux EFD_SEMAPHORE, EFD_NONBLOCK, EFD_CLOEXEC. */
    if (count > UINT32_MAX || (flags & ~UINT64_C(02004001)) != 0)
        return AETHER_INVALID;
    int64_t created =
        aether_memory_create_shared(page, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (created < 0)
        return (int)created;
    aether_handle_t memory = (aether_handle_t)created;
    int64_t address = aether_map_any(0, memory, 0, page,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    int result = (int)address;
    if (address >= 0) {
        struct aether_cdev_eventfd *state = (void *)(uintptr_t)address;
        atomic_init(&state->count, count);
        atomic_init(&state->sequence, 0);
        (void)aether_unmap(0, (uint64_t)address, page);
        uint64_t inode = synthetic_identifier();
        const struct posix_description initial = {
            .file = true,
            .entry = {.mode = 0600U,
                      .links = 1,
                      .identifier = inode,
                      .uid = process->euid,
                      .gid = process->egid},
            .inode = inode,
            .status = AETHER_POSIX_READ | AETHER_POSIX_WRITE |
                      ((flags & 04000U) != 0 ? AETHER_POSIX_NONBLOCK : 0),
            .kind = POSIX_DESCRIPTION_EVENTFD,
            .eventfd_memory = memory,
            .eventfd_semaphore = (flags & 1U) != 0};
        result = install_description(
            process, 0, &initial,
            (flags & 02000000U) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0);
    }
    if (result < 0) {
        (void)aether_destroy_handle(memory);
        return result;
    }
    control->arguments[0] = (uint64_t)result;
    return AETHER_OK;
}

int posix_eventfd_memory(struct posix_process *process,
                         struct aether_posix_control *control, uint32_t page) {
    uint64_t fd = control->arguments[0];
    if (fd >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[fd].description;
    if (description == NULL || description->kind != POSIX_DESCRIPTION_EVENTFD ||
        description->identifier != control->arguments[1])
        return AETHER_BAD_HANDLE;
    process->request->response.memory = description->eventfd_memory;
    process->request->response.length = page;
    process->request->response.rights =
        AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP |
        AETHER_RIGHT_INSPECT | AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER;
    control->arguments[0] = page;
    control->arguments[1] = description->eventfd_semaphore;
    return AETHER_OK;
}

int posix_install_sync(struct posix_process *process, aether_handle_t memory,
                       uint32_t minor, uint32_t flags) {
    uint64_t inode = synthetic_identifier();
    const struct posix_description initial = {
        .file = true,
        .entry = {.mode = 0400U, .links = 1, .identifier = inode},
        .inode = inode,
        .status = AETHER_POSIX_READ,
        .kind = POSIX_DESCRIPTION_SYNC,
        .sync_memory = memory,
        .sync_minor = minor};
    return install_description(process, 0, &initial, flags);
}

/* A socket on its own, before anything is on the other end of it. */
int posix_install_socket(struct posix_process *process, uint64_t inode,
                         uint32_t status, uint32_t flags,
                         const struct posix_socket *shape) {
    struct posix_socket *socket = posix_socket_alloc(shape);
    if (socket == NULL)
        return AETHER_NO_MEMORY;
    const struct posix_description initial = {
        .file = true,
        .entry = {.mode = 0140600U, .links = 1, .identifier = inode},
        .inode = inode,
        /* A socket's bytes are messages whether or not it has a far end yet:
           what a program does with one is `send` or `recv` either way, and a
           descriptor that changed kind on connect would be one the client had
           to be told about twice. */
        .status = status | AETHER_POSIX_MESSAGE,
        .kind = POSIX_DESCRIPTION_SOCKET,
        .socket = socket};
    int result = install_description(process, 0, &initial, flags);
    if (result < 0)
        posix_socket_free(socket);
    return result;
}

int posix_connect_description(struct posix_process *process,
                              uint32_t descriptor, struct posix_pipe_end *end,
                              struct posix_peer_credentials peer) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT || end == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return AETHER_BAD_HANDLE;
    if (description->pipe != NULL)
        return AETHER_POSIX_ALREADY_CONNECTED;
    int64_t channel =
        aether_duplicate_handle(end->channel, 0, AMBUS_CHANNEL_RIGHTS);
    if (channel < 0)
        return (int)channel;
    description->pipe = end;
    description->channel = (uint64_t)channel;
    description->status |= AETHER_POSIX_READ | AETHER_POSIX_WRITE;
    description->socket->peer = peer;
    posix_pipe_socket_options(end, description->socket->options);
    posix_description_publish(description);
    return AETHER_OK;
}

int posix_read_file(struct posix_process *process, uint32_t descriptor,
                    uint64_t expected, uint64_t requested, uint64_t *offset,
                    uint64_t *count) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description->identifier != expected ||
        (description->status & AETHER_POSIX_READ) == 0)
        return AETHER_BAD_HANDLE;
    if (!description->file)
        return AETHER_NOT_SUPPORTED;
    if ((description->entry.mode & 0170000U) == 0040000U)
        return AETHER_POSIX_IS_DIRECTORY;
    if ((description->entry.mode & 0170000U) != 0100000U)
        return AETHER_NOT_SUPPORTED;
    if (description->kind == POSIX_DESCRIPTION_MEMFD)
        description->entry.size = description->memfd->length;
    uint64_t position =
        atomic_load_explicit(&description->offset, memory_order_relaxed);
    do {
        *count = position < description->entry.size
                     ? description->entry.size - position
                     : 0;
        if (*count > requested)
            *count = requested;
    } while (!atomic_compare_exchange_weak_explicit(
        &description->offset, &position, position + *count,
        memory_order_acq_rel, memory_order_relaxed));
    *offset = position;
    posix_description_publish(description);
    return AETHER_OK;
}

int posix_duplicate_fd(struct posix_process *process, uint32_t source,
                       uint32_t target, bool exact, uint32_t flags) {
    if (source >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[source].description == NULL ||
        target >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    if ((flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    if (exact && source == target)
        return flags == 0 ? (int)target : AETHER_INVALID;
    if (!exact) {
        while (target < AETHER_POSIX_FD_LIMIT &&
               process->descriptors[target].description != NULL)
            ++target;
        if (target == AETHER_POSIX_FD_LIMIT)
            return AETHER_LIMIT;
    }
    (void)posix_close_fd(process, target);
    attach_descriptor(&process->descriptors[target],
                      process->descriptors[source].description, flags);
    return (int)target;
}

int posix_set_fd_flags(struct posix_process *process, uint32_t descriptor,
                       uint32_t flags) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    if ((flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    process->descriptors[descriptor].flags = flags;
    publish_descriptor(&process->descriptors[descriptor]);
    return AETHER_OK;
}

static uint32_t async_events(struct posix_description *file,
                             uint64_t *read_stamp, uint64_t *write_stamp) {
    uint32_t events = 0;
    /* Pin the alias while reusing the same readiness queries as poll. */
    ulock_lock(&descriptions.lock);
    struct posix_descriptor *alias = file->aliases;
    if (alias != NULL) {
        posix_pipe_stamp(alias->process, alias->number, read_stamp,
                         write_stamp);
        for (unsigned int direction = 0; direction < 2; ++direction) {
            struct aether_posix_control control = {
                .arguments = {alias->number, direction}};
            if (posix_pipe_poll_fd(alias->process, &control) != AETHER_OK)
                continue;
            if (control.arguments[0] != 0)
                events |= 1U << direction;
            if (control.arguments[2] != 0)
                events |= AETHER_POSIX_POLL_HANGUP;
            if (control.arguments[3] != 0)
                events |= AETHER_POSIX_POLL_ERROR;
        }
    }
    ulock_unlock(&descriptions.lock);
    return events;
}

int posix_set_status(struct posix_process *process, uint32_t descriptor,
                     uint32_t status) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if ((description->status & AETHER_POSIX_PATH) != 0)
        return AETHER_BAD_HANDLE;
    if ((status & ~(AETHER_POSIX_APPEND | AETHER_POSIX_NONBLOCK |
                    AETHER_POSIX_ASYNC)) != 0)
        return AETHER_INVALID;
    if (description->pipe == NULL && description->socket == NULL &&
        description->kind != POSIX_DESCRIPTION_PTY)
        status &= ~AETHER_POSIX_ASYNC;
    ulock_lock(&async_lock);
    struct posix_description **link = &async_descriptions;
    while (*link != NULL && *link != description)
        link = &(*link)->async_next;
    if ((status & AETHER_POSIX_ASYNC) == 0 && *link != NULL)
        *link = description->async_next;
    else if ((status & AETHER_POSIX_ASYNC) != 0 && *link == NULL) {
        description->async_next = async_descriptions;
        async_descriptions = description;
        description->async_read_stamp = description->async_write_stamp = 0;
        description->async_events =
            async_events(description, &description->async_read_stamp,
                         &description->async_write_stamp);
    }
    description->status =
        (description->status &
         (AETHER_POSIX_READ | AETHER_POSIX_WRITE | AETHER_POSIX_DATAGRAM |
          AETHER_POSIX_MESSAGE | AETHER_POSIX_DSYNC | AETHER_POSIX_SYNC |
          AETHER_POSIX_EVENTFD)) |
        status;
    ulock_unlock(&async_lock);
    posix_description_publish(description);
    return AETHER_OK;
}

int posix_async_owner(struct posix_process *process,
                      struct posix_description *description, bool setting,
                      int32_t *owner) {
    if (setting && *owner == INT32_MIN)
        return AETHER_INVALID;
    if (setting && *owner != 0) {
        int result =
            posix_signal_io(*owner, process->uid, process->euid, false);
        if (result != AETHER_OK)
            return result;
    }
    ulock_lock(&async_lock);
    if (setting) {
        description->async_owner = *owner;
        description->async_uid = process->uid;
        description->async_euid = process->euid;
    } else
        *owner = description->async_owner;
    ulock_unlock(&async_lock);
    return AETHER_OK;
}

bool posix_async_poll(void) {
    bool work = false;
    ulock_lock(&async_lock);
    for (struct posix_description *file = async_descriptions; file != NULL;
         file = file->async_next) {
        uint64_t read_stamp = 0, write_stamp = 0;
        uint32_t events = async_events(file, &read_stamp, &write_stamp);
        bool changed =
            (events & ~file->async_events) != 0 ||
            (read_stamp != 0 && read_stamp != file->async_read_stamp) ||
            (write_stamp != 0 && write_stamp != file->async_write_stamp);
        file->async_events = events;
        file->async_read_stamp = read_stamp;
        file->async_write_stamp = write_stamp;
        if (changed && file->async_owner != 0)
            work |= posix_signal_io(file->async_owner, file->async_uid,
                                    file->async_euid, true) == AETHER_OK;
    }
    ulock_unlock(&async_lock);
    return work;
}

int64_t posix_seek(struct posix_process *process, uint32_t descriptor,
                   int64_t offset, uint32_t whence) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT ||
        process->descriptors[descriptor].description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    bool directory =
        description->file && (description->entry.mode & 0170000U) == 0040000U;
    if (directory && whence != 0 && !(whence == 1 && offset == 0))
        return AETHER_INVALID;
    /* A file has a position, and so does a device whose bytes are at places a
     * caller can name -- which is what a disk is, and why its size is a
     * property of the device: seeking to the end is how a caller asks how large
     * it is. */
    uint32_t type = description->entry.mode & 0170000U;
    if (description->file && !directory && type != 0100000U && type != 0060000U)
        return AETHER_POSIX_ILLEGAL_SEEK;
    if (whence > 2 || (whence == 2 && !description->file))
        return AETHER_NOT_SUPPORTED;
    if (description->kind == POSIX_DESCRIPTION_MEMFD)
        description->entry.size = description->memfd->length;
    uint64_t position =
        atomic_load_explicit(&description->offset, memory_order_relaxed);
    uint64_t next;
    do {
        uint64_t base = whence == 0   ? 0
                        : whence == 1 ? position
                                      : description->entry.size;
        if ((offset < 0 && UINT64_C(0) - (uint64_t)offset > base) ||
            (offset >= 0 && (uint64_t)offset > INT64_MAX - base))
            return AETHER_INVALID;
        next = base + (uint64_t)offset;
    } while (!atomic_compare_exchange_weak_explicit(
        &description->offset, &position, next, memory_order_acq_rel,
        memory_order_relaxed));
    posix_description_publish(description);
    return (int64_t)next;
}
