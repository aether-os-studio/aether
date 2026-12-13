#include "inet.h"
#include "state.h"
#include "blockclient.h"
#include "cdevclient.h"
#include "usbclient.h"
#include "drivers.h"
#include "pci.h"
#include "drmclient.h"
#include "dmabuf.h"
#include "cgroupfs.h"
#include "exec.h"
#include "files.h"
#include "flock.h"
#include "fsclient.h"
#include "inotify.h"
#include "inputclient.h"
#include "memfd.h"
#include "pager.h"
#include "pipe.h"
#include "pollwatch.h"
#include "socket.h"
#include "control.h"
#include "credential.h"
#include "group.h"
#include "limits.h"
#include "loader.h"
#include "nodes.h"
#include "procfs.h"
#include "pty.h"
#include "signal.h"
#include "soundclient.h"
#include "sysfs.h"
#include "terminal.h"
#include "vfs.h"
#include "vt.h"
#include "work.h"
#include <aether/ambus.h>
#include <aether/net-link.h>
#include <aether/boot.h>
#include <aether/cpu.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define SIGNAL_INTERVAL UINT64_C(1000000)
#define MONITOR_INTERVAL UINT64_C(20000000)
#define IDLE_MONITOR_INTERVAL UINT64_C(250000000)
#define RESPONSE_TIMEOUT UINT64_C(1000000000)

/* Bound how long request bursts can postpone the service loop's own work. */
#define HOT_TURNS 32U

/* The queue this server is told on when a program's queue has something in it.
 */
aether_handle_t posix_watcher;
static uintptr_t watcher_mapping;

/* The readiness words the kernel sets for this server, and how many there are:
 * one per watch slot, in the watcher queue's own mapping, at the offset the
 * queue names. */
static _Atomic uint64_t *watcher_ready;
static uint32_t watcher_ready_count;

/* Whether this slot's word says its program has something, without taking it.
 */
static bool posix_ready_set(size_t slot) {
    return slot < watcher_ready_count &&
           atomic_load_explicit(&watcher_ready[slot], memory_order_acquire) !=
               0;
}

/* Take this slot's word, so that the next arrival is what sets it again. */
static bool posix_ready_take(size_t slot) {
    return slot < watcher_ready_count &&
           atomic_exchange_explicit(&watcher_ready[slot], 0,
                                    memory_order_acquire) != 0;
}

/* Put back a word that was taken and not spent. */
static void posix_ready_restore(size_t slot) {
    if (slot < watcher_ready_count)
        atomic_store_explicit(&watcher_ready[slot], 1, memory_order_release);
}

/* What a turn says to the server's own loop when it is done with a request. */
static aether_handle_t poke_queue;
static aether_handle_t poke_channel;
static uintptr_t poke_mapping;
static aether_handle_t service_queue;
static aether_handle_t service_channel;
static uintptr_t service_mapping;
static _Atomic bool poke_pending;
static _Atomic bool service_pending;

static void notify_once(aether_handle_t channel, _Atomic bool *pending) {
    if (atomic_exchange_explicit(pending, true, memory_order_acq_rel))
        return;
    struct aether_message mark = {.cookie = 1};
    (void)aether_channel_send(channel, &mark);
}

static void posix_poke(size_t slot) {
    posix_ready_restore(slot);
    notify_once(poke_channel, &poke_pending);
}

static void worker_done(size_t slot) {
    posix_poke(slot);
    notify_once(service_channel, &service_pending);
}

/* Driver completions are handled independently of request dispatch. */
#define POSIX_SERVICE_QUEUES (14U + POSIX_FSCLIENT_SESSIONS - 1U)
#define POSIX_SERVICE_INTERVAL UINT64_C(1000000)

static struct aether_archive archive;

/* The device nodes devtmpfs publishes at /dev. */
static const struct posix_device boot_devices[] = {
    {.name = "console",
     .mode = 0020600,
     .device = AETHER_DEVICE_CONSOLE,
     .subsystem = "tty"},
    {.name = "tty",
     .mode = 0020666,
     .device = AETHER_DEVICE_TTY,
     .subsystem = "tty"},
    /* The multiplexer a pseudoterminal is made by opening, and the only node
       here whose open does something rather than recording something: what it
       makes is a pair, and the slave of that pair is published as `/dev/pts/N`
       at the moment it is made. */
    {.name = "ptmx",
     .mode = 0020666,
     .device = AETHER_DEVICE_PTMX,
     .subsystem = "tty"},
    /* The virtual terminals, and the reason they are named separately: one of
       these is what a program opens when it means the screen, and /dev/tty is
       what it opens when it means the terminal it is already talking to. */
    {.name = "tty0",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(0),
     .subsystem = "tty"},
    {.name = "tty1",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(1),
     .subsystem = "tty"},
    {.name = "tty2",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(2),
     .subsystem = "tty"},
    {.name = "tty3",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(3),
     .subsystem = "tty"},
    {.name = "tty4",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(4),
     .subsystem = "tty"},
    {.name = "tty5",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(5),
     .subsystem = "tty"},
    {.name = "tty6",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(6),
     .subsystem = "tty"},
    {.name = "tty7",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(7),
     .subsystem = "tty"},
    {.name = "tty8",
     .mode = 0020666,
     .device = AETHER_DEVICE_VT(8),
     .subsystem = "tty"},
    {.name = "null",
     .mode = 0020666,
     .device = AETHER_DEVICE_NULL,
     .subsystem = "mem"},
    {.name = "zero",
     .mode = 0020666,
     .device = AETHER_DEVICE_ZERO,
     .subsystem = "mem"},
    {.name = "random",
     .mode = 0020666,
     .device = AETHER_DEVICE_RANDOM,
     .subsystem = "mem"},
    {.name = "urandom",
     .mode = 0020666,
     .device = AETHER_DEVICE_URANDOM,
     .subsystem = "mem"},
    {.name = "kmsg",
     .mode = 0020666,
     .device = AETHER_DEVICE_KMSG,
     .subsystem = "mem"}};
static const struct aether_bootstrap *boot;
static aether_handle_t endpoint_queue;
static aether_handle_t endpoint_channel;
static uintptr_t endpoint_mapping;
static uint32_t page_size;

/* The initramfs image. */
static uintptr_t image_mapping;
static uint64_t image_size;
static aether_handle_t image_handle;
static _Atomic size_t initramfs_readers;
static bool initramfs_wanted;

/* The request a cookie names among a process's, which is the one that is
 * answering when the answer is being built by the dispatcher and has to be
 * looked up when it is not. */
static struct posix_request *answering_request(struct posix_process *process,
                                               uint64_t cookie) {
    struct posix_request *request = process->request;
    if (request != NULL && request->process == process &&
        request->completion.cookie == cookie)
        return request;
    return posix_request_find(process, cookie);
}

static uint32_t
completion_operation(const struct aether_completion *completion);

/* A process has one cancellation slot for WAIT, so another WAIT must stay
 * queued while one is parked. */
static bool process_waiting(const struct posix_process *process) {
    if (process->parked == 0)
        return false;
    const struct aether_queue_header *header =
        (const void *)process->queue_mapping;
    const unsigned char *base = (const void *)header;
    const struct aether_queue_consumer *consumer =
        (const void *)(base + header->consumer_offset);
    uint64_t head = atomic_load_explicit(&consumer->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&header->tail, memory_order_acquire);
    /* Let receive handle empty and malformed queues as usual. */
    if (head >= tail || tail - head > header->capacity)
        return false;
    const struct aether_completion *entries =
        (const void *)(base + header->entries_offset);
    return completion_operation(&entries[head & (header->capacity - 1)]) ==
           AETHER_POSIX_WAIT;
}

/* Whether an answer of this process's is built and not sent. */
static bool process_answering(const struct posix_process *process) {
    return process->answering != 0;
}

/* Whether a request of this process may be handed to a turn to run. */
static bool process_available(const struct posix_process *process) {
    return process != NULL && process->dispatchable && process->pid != 0 &&
           process->working == 0 && !process->tearing_down &&
           !process->exit_pending && !process->reap_pending;
}

/* The same question about the request, which is what the searches below ask:
 * a request whose process cannot be given one is not run again. */
static bool request_available(const struct posix_request *request) {
    return process_available(request->process) && !request->responding;
}

/* Take the process for this request, and say whether it could be taken. */
static bool take_request(struct posix_request *request) {
    struct posix_process *process = request->process;
    if (process == NULL)
        return false;
    ulock_lock(&posix_process_pool.lock);
    if (process->working != 0 || process->tearing_down ||
        process->reap_pending || process->exit_pending) {
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    atomic_fetch_add_explicit(&process->working, 1, memory_order_relaxed);
    ulock_unlock(&posix_process_pool.lock);
    return true;
}

static void run_work(const struct posix_work *work);

/* Hand a request to a turn, and say whether there was room for it. */
static bool post_request(struct posix_request *request, uint32_t kind) {
    if (!take_request(request))
        return false;
    /* Every request that is not answered on the loop goes to a turn, including
     * the ones that start a program. */
    request->queued = false;
    if (posix_work_try_post(request->process->slot, (uintptr_t)request, kind))
        return true;
    request->queued = kind == POSIX_WORK_FRESH;
    posix_finish(request->process);
    return false;
}

/* The searches the serving loop makes through the requests in flight, one
 * predicate each. */

/* A parked `WAIT` of this process's, whose child may have changed state. */
static bool waiting_request(const struct posix_request *request,
                            const void *context) {
    return request->process == context && request->waiting;
}

/* A parked request whose own I/O or session allocation can now progress. */
static bool deferred_file_request(const struct posix_request *request,
                                  const void *context) {
    (void)context;
    if (!request_available(request) ||
        (!request->file_waiting && !request->file_deferred))
        return false;
    /* Every term here says "the thing this waits for has moved on": the
     * services are asked whether they are still waiting, and a terminal is
     * asked whether the pair has changed since the read that found nothing. */
    /* A request that reaches the filesystem is frozen while no one serves it:
     * running it again would only find the same absence. */
    if (request->file_filesystem && posix_fsclient_frozen())
        return false;
    bool terminal_waiting =
        request->file_terminal &&
        request->file_terminal_generation == posix_pty_generation();
    return (!request->file_filesystem ||
            (!posix_fsclient_pending(request->identifier) &&
             !posix_fsclient_owned_by(request->identifier,
                                      request->file_order))) &&
           !posix_blockclient_pending() &&
           !posix_inputclient_pending(request->file_device) &&
           !terminal_waiting;
}

/* A receive parked for a message, with one now to receive. */
static bool waiting_message_request(const struct posix_request *request,
                                    const void *context) {
    (void)context;
    if (!request_available(request) || !request->message_waiting ||
        request->message_completion.control_length !=
            sizeof(struct aether_posix_control))
        return false;
    if (request->connect_listener != NULL)
        return posix_socket_connect_ready(request);
    struct aether_posix_control waited;
    memcpy(&waited, request->message_completion.control, sizeof(waited));
    if (waited.operation == AETHER_POSIX_SOCKET_CONNECT_ADDRESS &&
        waited.arguments[0] < AETHER_POSIX_FD_LIMIT) {
        struct posix_description *description =
            request->process->descriptors[waited.arguments[0]].description;
        return description == NULL || description->socket == NULL ||
               description->socket->inet == NULL ||
               posix_inet_connect_ready(description->socket);
    }
    return posix_pipe_message_ready(request->process, waited.arguments[0]);
}

/* A send parked for room in a ring, with room now. */
static bool waiting_room_request(const struct posix_request *request,
                                 const void *context) {
    (void)context;
    if (!request_available(request) || !request->room_waiting ||
        request->message_completion.control_length !=
            sizeof(struct aether_posix_control))
        return false;
    struct aether_posix_control waited;
    memcpy(&waited, request->message_completion.control, sizeof(waited));
    /* A send addressed to a name is never parked -- it is answered when the
     * ring has no room -- so this is only ever asked of one to a descriptor. */
    return posix_pipe_room_ready(request->process, waited.arguments[0],
                                 waited.arguments[1]);
}

/* An accept parked on a listener, with a connection waiting now. */
static bool waiting_accept_request(const struct posix_request *request,
                                   const void *context) {
    (void)context;
    if (!request_available(request) || !request->accept_waiting ||
        request->message_completion.control_length !=
            sizeof(struct aether_posix_control))
        return false;
    struct aether_posix_control waited;
    memcpy(&waited, request->message_completion.control, sizeof(waited));
    return posix_socket_accept_ready(request->process, waited.arguments[0]);
}

/* A mount parked on the filesystem or on the service that serves it. */
static bool waiting_mount_request(const struct posix_request *request,
                                  const void *context) {
    (void)context;
    if (!request_available(request) || !request->mount_waiting)
        return false;
    if (posix_fsclient_pending(request->identifier) ||
        posix_blockclient_pending())
        return false;
    if (posix_fsclient_owned_by(request->identifier, 0))
        return false;
    return !request->mount_service || posix_fsclient_ready();
}

/* A virtual terminal that was waited for and is the one being looked at. */
static bool waiting_vt_request(const struct posix_request *request,
                               const void *context) {
    (void)context;
    if (!request_available(request) || !request->vt_waiting)
        return false;
    return request->vt_wait_number == posix_vt_active();
}

static bool fresh_request_ready(const struct posix_request *request,
                                const void *context) {
    (void)context;
    return request->queued && request_available(request);
}

/* An answer that is built and not sent. */
static bool answering_request_ready(const struct posix_request *request,
                                    const void *context) {
    (void)context;
    /* A request a turn is still holding is one whose answer is not ready to be
     * sent: sending it and then letting the record go would be letting go of
     * memory the turn is still reading, which is what the count on the process
     * is here to say. */
    const struct posix_process *process = request->process;
    if (!process_available(process))
        return false;
    return request->responding;
}

void posix_response(struct posix_process *process,
                    struct aether_posix_control *control, int result,
                    uint64_t cookie) {
    /* Driver access must be published before a client uses the reply. */
    posix_terminal_flush();
    struct posix_request *request = answering_request(process, cookie);
    if (request == NULL)
        return;
    control->version = AETHER_POSIX_VERSION;
    control->status = result;
    /* The reply's `flags` is an answer for the operations that answer in it,
     * which are the ones that say the kind of a filesystem, the mount a file is
     * in, or the group a message from the machine was delivered on. */
    if (control->operation != AETHER_POSIX_PATH_STATFS &&
        control->operation != AETHER_POSIX_FD_STATFS &&
        control->operation != AETHER_POSIX_PATH_STAT &&
        control->operation != AETHER_POSIX_FD_DATA &&
        control->operation != AETHER_POSIX_RECEIVE_MESSAGE)
        control->flags = 0;
    request->response.cookie = cookie;
    request->response.control_length = sizeof(*control);
    memcpy(request->response.control, control, sizeof(*control));
    if (process->reply != 0 && !process->disconnecting &&
        aether_channel_send(process->reply, &request->response) == AETHER_OK) {
        posix_request_end(request);
        return;
    }
    posix_request_respond(request, true);
}

static bool arguments_valid(const struct aether_posix_control *control,
                            unsigned int used) {
    if (control->version != AETHER_POSIX_VERSION || control->status != 0 ||
        control->flags != 0)
        return false;
    for (unsigned int index = used; index < 6; ++index) {
        if (control->arguments[index] != 0)
            return false;
    }
    return true;
}

static bool child_matches(const struct posix_process *parent,
                          const struct posix_process *child, int64_t pid,
                          uint32_t flags) {
    if ((flags & AETHER_POSIX_WAIT_GROUP) != 0)
        return child->pid != 0 && child->ppid == parent->pid &&
               child->pgid == (pid == 0 ? parent->pgid : (uint64_t)pid);
    return child->pid != 0 && child->ppid == parent->pid &&
           (pid == -1 || (pid > 0 && child->pid == (uint64_t)pid) ||
            (pid == 0 && child->pgid == parent->pgid) ||
            (pid < -1 && child->pgid == UINT64_C(0) - (uint64_t)pid));
}

static bool post_process(struct posix_process *process, uint32_t kind);

/* The wait status of a program the kernel has already ended, or false while
 * it runs: read on its own turn, and on the turn of the parent waiting. */
static bool ended_program(struct posix_process *process, uint32_t *status) {
    if (process->state != AETHER_POSIX_RUNNING || process->thread == 0)
        return false;
    struct aether_program_info info;
    if (aether_program_info(process->thread, &info) != AETHER_OK ||
        info.state != AETHER_PROGRAM_DEAD)
        return false;
    uint32_t code = process->signal_exit != 0 &&
                            info.exit_reason == AETHER_EXIT_TERMINATED &&
                            info.exit_code == process->signal_exit
                        ? process->signal_exit
                    : info.exit_reason == AETHER_EXIT_NORMAL
                        ? ((uint32_t)info.exit_code & 255U) << 8
                    : info.exit_reason == AETHER_EXIT_FAULT ? 11U
                    : info.exit_reason == AETHER_EXIT_PANIC ? 6U
                                                            : 9U;
    if (status == NULL)
        return true;
    if (info.exit_reason == AETHER_EXIT_FAULT) {
        char message[128];
        usnprintf(
            message, sizeof(message),
            "posix: %s (pid %u, program %llu) died with fault status %lld\n",
            process->comm, process->pid, (unsigned long long)info.identifier,
            (long long)info.exit_code);
        (void)aether_log_print(AETHER_LOG_WARN, message, strlen(message));
    }
    *status = code;
    return true;
}

static bool wait_child(struct posix_process *parent, int64_t pid,
                       uint32_t flags, struct aether_posix_control *control,
                       int *result) {
    bool found = false;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *child = posix_processes[index];
        if (child == NULL || child->reap_pending ||
            child->state == AETHER_POSIX_REAPED ||
            !child_matches(parent, child, pid, flags))
            continue;
        found = true;
        if (child->tearing_down)
            continue;
        /* Everything this reports is a thing that happened once and is then
         * either collected or left; `AETHER_POSIX_WNOWAIT` is the difference.
         */
        uint32_t keeping = flags & AETHER_POSIX_WNOWAIT;
        /* A child ends on its own turn, and that turn can be a whole monitor
         * interval away: a wait for it is a reason for that turn to be now. */
        if (child->state == AETHER_POSIX_RUNNING && ended_program(child, NULL))
            (void)post_process(child, POSIX_WORK_MONITOR);
        if (child->state == AETHER_POSIX_ZOMBIE &&
            (flags & AETHER_POSIX_WAIT_NOEXIT) == 0) {
            ulock_lock(&posix_process_pool.lock);
            if (child->tearing_down || child->reap_pending ||
                child->state != AETHER_POSIX_ZOMBIE) {
                ulock_unlock(&posix_process_pool.lock);
                continue;
            }
            control->arguments[0] = child->pid;
            control->arguments[1] = child->wait_status;
            control->arguments[2] = child->uid;
            ulock_unlock(&posix_process_pool.lock);
            if (keeping == 0)
                posix_reap(child);
            *result = AETHER_OK;
            return true;
        }
        if ((flags & AETHER_POSIX_WUNTRACED) != 0 && child->stop_event != 0) {
            control->arguments[0] = child->pid;
            control->arguments[1] = (child->stop_event << 8) | 0x7fU;
            control->arguments[2] = child->uid;
            if (keeping == 0)
                child->stop_event = 0;
            *result = AETHER_OK;
            return true;
        }
        if ((flags & AETHER_POSIX_WCONTINUED) != 0 && child->continued_event) {
            control->arguments[0] = child->pid;
            control->arguments[1] = 0xffffU;
            control->arguments[2] = child->uid;
            if (keeping == 0)
                child->continued_event = false;
            *result = AETHER_OK;
            return true;
        }
    }
    control->arguments[0] = 0;
    control->arguments[1] = 0;
    *result = found ? AETHER_OK : AETHER_NOT_FOUND;
    return !found || (flags & AETHER_POSIX_WNOHANG) != 0;
}

void posix_cancel_wait(struct posix_process *process, uint64_t cookie) {
    process->cancel_cookie = cookie;
    process->wait_cancelled = true;
}

/* The operations that can have to reach the filesystem service. */
static bool file_operation(uint32_t operation) {
    switch (operation) {
    case AETHER_POSIX_SENDFILE:
    case AETHER_POSIX_FD_SEEK:
    case AETHER_POSIX_MAP_FILE_SYNC:
    case AETHER_POSIX_RECORD_LOCK:
    case AETHER_POSIX_OPEN:
    case AETHER_POSIX_PATH_STAT:
    case AETHER_POSIX_PATH_ACCESS:
    case AETHER_POSIX_PATH_STATFS:
    case AETHER_POSIX_FD_STATFS:
    case AETHER_POSIX_FD_PATH:
    case AETHER_POSIX_FD_DATA:
    case AETHER_POSIX_FD_READ:
    case AETHER_POSIX_FD_READAHEAD:
    case AETHER_POSIX_FD_READ_DATA:
    case AETHER_POSIX_FD_WRITE_DATA:
    case AETHER_POSIX_FD_IOCTL:
    case AETHER_POSIX_CHDIR:
    case AETHER_POSIX_CHROOT:
    case AETHER_POSIX_GETCWD:
    case AETHER_POSIX_MKDIR:
    case AETHER_POSIX_UNLINK:
    case AETHER_POSIX_READLINK:
    /* Making a link and moving a name are the same wait as making or removing
     * one: both resolve paths, and a path can be in a filesystem a driver
     * serves. */
    case AETHER_POSIX_SYMLINK:
    case AETHER_POSIX_RENAME:
    case AETHER_POSIX_LINK:
    case AETHER_POSIX_TRUNCATE:
    case AETHER_POSIX_FTRUNCATE:
    case AETHER_POSIX_CHMOD:
    case AETHER_POSIX_FCHMOD:
    case AETHER_POSIX_CHOWN:
    case AETHER_POSIX_MKNOD:
    case AETHER_POSIX_UTIMENSAT:
    case AETHER_POSIX_FSYNC:
    case AETHER_POSIX_READ_DIRECTORY:
    case AETHER_POSIX_FCHDIR:
    case AETHER_POSIX_SPAWN_IMAGE:
    case AETHER_POSIX_EXEC:
    /* Binding a socket and connecting one both resolve a path, and a path can
     * be in a filesystem a driver serves: the name a socket is bound to may be
     * on a disk, and finding it is the same wait as finding any other file. */
    case AETHER_POSIX_SOCKET_BIND:
    case AETHER_POSIX_SOCKET_CONNECT:
    /* Watching a name resolves it, so it is the same wait as naming one
     * anywhere else -- and it is a watch on the resolved name that the events
     * are matched against, so it has to be the same resolution. */
    case AETHER_POSIX_INOTIFY_ADD_WATCH:
    case AETHER_POSIX_SETXATTR:
    case AETHER_POSIX_GETXATTR:
    case AETHER_POSIX_LISTXATTR:
    case AETHER_POSIX_REMOVEXATTR:
    case AETHER_POSIX_NAME_TO_HANDLE:
        return true;
    default:
        return false;
    }
}

/* Whether AETHER_BUSY from this operation is an answer rather than a wait. */
static bool busy_is_an_answer(uint32_t operation) {
    return operation == AETHER_POSIX_EXEC || operation == AETHER_POSIX_SPAWN ||
           operation == AETHER_POSIX_SPAWN_IMAGE;
}

/* A file request the filesystem cannot answer yet leaves its client blocked
 * rather than failed: the completion it arrived on is kept with the process, so
 * that the same request can be run again from the top once the answer is there.
 */
static int dispatch_file(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t capability,
                         const struct aether_completion *completion) {
    struct posix_request *request = process->request;
    request->file_waiting = false;
    request->file_deferred = false;
    request->file_terminal = false;
    request->file_terminal_generation = posix_pty_generation();
    /* Which device the wait is on, kept beside the flags above for the same
     * reason `file_terminal` is: it says which of the services this request has
     * to wait for, and the pass that runs parked requests again needs it to ask
     * about the right one. */
    request->file_device = posix_file_request_device(process, control);
    /* Which request is waiting is the record itself now, so the retry below
     * asks about the client by the cookie the record carries -- the completion
     * it arrived on, which does not change while it waits. */
    /* Only a request that can reach the filesystem is deferred behind one that
     * is using it. */
    /* Whether the request can reach the filesystem, read out of it while it is
     * still the request. */
    bool local = posix_file_request_is_local(process, control);
    /* Kept for the pass that runs parked requests again: a request that
     * reaches the filesystem waits for the service that serves it. */
    request->file_filesystem = !local;
    request->file_order = posix_file_request_order(process, control);
    if (!local &&
        posix_fsclient_owned_by(request->identifier, request->file_order)) {
        request->file_deferred = true;
        request->file_completion = *completion;
        return AETHER_OK;
    }
    int result = posix_file_request(process, control, capability, completion);
    if (request->connect_listener != NULL) {
        posix_fsclient_release(request->identifier);
        if (posix_signal_announced(process))
            return AETHER_INTERRUPTED;
        request->message_waiting = true;
        request->message_completion = *completion;
        return AETHER_OK;
    }
    /* What AETHER_BUSY means, by who was asked. */
    bool queued = result == AETHER_BUSY &&
                  ((!busy_is_an_answer(control->operation) && !local) ||
                   /* And a refusal that is the client's is a wait for every
                      operation that can be refused by it, including the ones
                      whose AETHER_BUSY is otherwise an answer. */
                   (!local && posix_fsclient_owned_by(request->identifier,
                                                      request->file_order)) ||
                   posix_fsclient_pending(request->identifier) ||
                   posix_blockclient_busy() ||
                   posix_inputclient_pending(request->file_device) ||
                   posix_pty_pending());
    if (queued) {
        /* A signal that is already waiting is not one to block through. */
        if (posix_signal_announced(process)) {
            posix_fsclient_release(request->identifier);
            return AETHER_INTERRUPTED;
        }
        request->file_waiting = true;
        request->file_completion = *completion;
        /* Do not occupy a session while waiting for a local device. */
        if (posix_fsclient_idle(request->identifier))
            posix_fsclient_release(request->identifier);
        return AETHER_OK;
    }
    /* Giving the client back by the cookie rather than outright, because a
     * request that could not reach the filesystem never took it: `finish`
     * clears the hold without asking who held it, which for a read of a
     * keyboard arriving while a program is being loaded would be this request
     * handing back the load's own client. */
    posix_fsclient_release(request->identifier);
    return result;
}

/* Give up what the old root was made of, once nothing is still reading it. */
static void release_initramfs(void) {
    if (initramfs_readers != 0) {
        initramfs_wanted = true;
        return;
    }
    initramfs_wanted = false;
    posix_vfs_forget_volume(image_handle);
    if (image_mapping != 0)
        (void)aether_unmap(0, image_mapping, image_size);
    if (image_handle != 0)
        (void)aether_destroy_handle(image_handle);
    image_mapping = 0;
    image_size = 0;
    image_handle = 0;
}

void posix_initramfs_hold(void) {
    atomic_fetch_add_explicit(&initramfs_readers, 1, memory_order_relaxed);
}

void posix_initramfs_drop(void) {
    /* Counted rather than cleared, because the description that drops this is
     * not the one that took it: a program closes a file its own way, and what
     * is being told is the image, which waits for all of them. */
    size_t readers =
        atomic_load_explicit(&initramfs_readers, memory_order_acquire);
    if (readers == 0)
        return;
    if (atomic_fetch_sub_explicit(&initramfs_readers, 1,
                                  memory_order_acq_rel) == 1 &&
        initramfs_wanted)
        release_initramfs();
}

/* The byte functions this build of the C library carries, and nothing else: two
 * strings are the same when they are as long as each other and the bytes agree.
 */
static bool named(const char *text, const char *name) {
    size_t length = strlen(name);
    return strlen(text) == length && memcmp(text, name, length) == 0;
}

static bool mount_number(const char *value, const char *end, uint32_t base,
                         uint32_t maximum, uint32_t *out) {
    if (value == end)
        return false;
    uint32_t number = 0;
    for (; value != end; ++value) {
        uint32_t digit = (uint32_t)((unsigned char)*value - '0');
        if (digit >= base || number > (maximum - digit) / base)
            return false;
        number = number * base + digit;
    }
    *out = number;
    return true;
}

static int mount_tmpfs(const char *path,
                       const struct posix_mount_origin *origin,
                       struct posix_owner owner, const char *options) {
    uint32_t mode = 01777;
    while (*options != '\0') {
        const char *end = options;
        while (*end != '\0' && *end != ',')
            ++end;
        size_t length = (size_t)(end - options);
        if (length >= 5 && memcmp(options, "mode=", 5) == 0) {
            if (!mount_number(options + 5, end, 8, 07777, &mode))
                return AETHER_INVALID;
        } else if (length >= 4 && memcmp(options, "uid=", 4) == 0) {
            if (!mount_number(options + 4, end, 10, UINT32_MAX - 1, &owner.uid))
                return AETHER_INVALID;
        } else if (length >= 4 && memcmp(options, "gid=", 4) == 0) {
            if (!mount_number(options + 4, end, 10, UINT32_MAX - 1, &owner.gid))
                return AETHER_INVALID;
        }
        options = *end == ',' ? end + 1 : end;
    }
    return posix_nodes_mount(path, origin, mode, owner);
}

/* Mount a filesystem the server can make on demand, by the name a program asked
 * for. */
static int mount_filesystem(const struct posix_process *process,
                            const char *source, const char *type,
                            const char *path, uint64_t flags,
                            const char *options) {
    /* What the table reports the mount as is what the program asked for, not
     * what answered it: a tmpfs and a devtmpfs are two names here and one
     * implementation underneath, and a program that mounted a devtmpfs has a
     * devtmpfs, whatever serves it. */
    struct posix_mount_origin origin = {.source =
                                            source[0] != 0 ? source : NULL,
                                        .type = type,
                                        .flags = (uint32_t)flags};
    /* Every flag the protocol carries is kept on the mount rather than being
     * answered here, because all five are promises about the filesystem's whole
     * life and none of them is about making it. */
    /* Linux's ramfs and tmpfs both provide an in-memory directory tree. */
    if (named(type, "tmpfs") || named(type, "ramfs"))
        return mount_tmpfs(path, &origin, posix_credential_owner(process),
                           options);
    if (named(type, "devtmpfs"))
        return posix_nodes_devtmpfs(path, &origin);
    if (named(type, "proc"))
        return posix_procfs_mount(path, &origin);
    if (named(type, "sysfs"))
        return posix_sysfs_mount(path, &origin);
    /* A cgroup2 hierarchy is not a budget here and does not pretend to be one;
     * see cgroupfs.h for what it does and does not answer for. */
    if (named(type, "cgroup2"))
        return posix_cgroupfs_mount(path, &origin);
    return AETHER_NOT_SUPPORTED;
}

/* A mount whose source names a device is one a driver serves over the bus, and
 * the device number says which driver. */
static int mount_device(const char *source, const char *target,
                        uint64_t flags) {
    struct aether_archive_entry entry;
    int result = posix_vfs_lookup(source, &entry);
    if (result != AETHER_OK)
        return result;
    if ((entry.mode & 0170000U) != 0060000U ||
        !posix_blockclient_owns(entry.device))
        return AETHER_NOT_SUPPORTED;
    char service[POSIX_FSCLIENT_SERVICE_MAX];
    result = posix_blockclient_filesystem(entry.device, service);
    if (result != AETHER_OK)
        return result;
    result = posix_fsclient_request(boot->endpoint, service, target, source,
                                    (uint32_t)entry.device, (uint32_t)flags);
    /* Being told the filesystem is already at that path is being told the
     * caller has what it asked for. */
    return result == AETHER_EXISTS ? AETHER_OK : result;
}

/* The mount call: what a program asks of the mount table, which is the
 * server's. */
static int mount_request(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion) {
    if (!posix_capable(process, AETHER_POSIX_CAP_SYS_ADMIN))
        return AETHER_POSIX_PERMISSION;
    uint64_t operation = control->arguments[0];
    if (operation != AETHER_POSIX_MOUNT_MOVE &&
        operation != AETHER_POSIX_MOUNT_BIND &&
        operation != AETHER_POSIX_MOUNT_NEW &&
        operation != AETHER_POSIX_MOUNT_REMOUNT &&
        operation != AETHER_POSIX_MOUNT_UNMOUNT)
        return AETHER_INVALID;
    /* What the mount asks of the filesystem beyond which kind it is. */
    uint64_t flags = control->arguments[1];
    if (operation == AETHER_POSIX_MOUNT_UNMOUNT) {
        if ((flags & ~(uint64_t)(AETHER_POSIX_UMOUNT_DETACH |
                                 AETHER_POSIX_UMOUNT_NOFOLLOW)) != 0)
            return AETHER_INVALID;
    } else if ((flags & ~(uint64_t)(AETHER_POSIX_MOUNT_NOSUID |
                                    AETHER_POSIX_MOUNT_NODEV |
                                    AETHER_POSIX_MOUNT_NOEXEC |
                                    AETHER_POSIX_MOUNT_STRICTATIME |
                                    AETHER_POSIX_MOUNT_READ_ONLY)) != 0)
        return AETHER_INVALID;
    /* A request part-way through the filesystem service is a sequence of calls
     * about paths as they are. */
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length < 3 ||
        completion->length > 4 * AETHER_POSIX_PATH_MAX)
        return AETHER_INVALID;
    uint64_t size =
        (completion->length + page_size - 1U) & ~((uint64_t)page_size - 1U);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    const char *text = (const char *)(uintptr_t)window;
    size_t length = (size_t)completion->length;
    /* Each string ends before the request does, and the last one ends exactly
     * where the request does: anything else is not four strings and is refused
     * rather than read past. */
    size_t ends[4];
    size_t cursor = 0;
    bool terminated = true;
    for (size_t index = 0; index < 4 && terminated; ++index) {
        while (cursor < length && text[cursor] != 0)
            ++cursor;
        terminated = cursor < length;
        ends[index] = cursor;
        ++cursor;
    }
    if (!terminated || ends[3] + 1 != length) {
        (void)aether_unmap(0, (uint64_t)window, size);
        return AETHER_INVALID;
    }
    const char *source = text;
    const char *target = text + ends[0] + 1;
    const char *type = text + ends[1] + 1;
    const char *options = text + ends[2] + 1;
    bool source_named = ends[0] != 0;
    bool target_named = ends[1] != ends[0] + 1;
    bool type_named = ends[2] != ends[1] + 1;
    int result;
    /* Whether what the mount is waiting for is the service that serves the
     * filesystem it names, as against an answer to a call it has out. */
    bool service = false;
    /* The kinds the server makes itself it makes out of the type alone: what a
     * caller calls the thing it is mounting is its own business, and a tmpfs is
     * made out of nothing. */
    /* Where a mount lands is where the path leads rather than the text of the
     * path, and the two are not always the same. */
    struct aether_archive_entry place;
    char resolved[AETHER_POSIX_PATH_MAX];
    const char *where = target;
    int placement = target_named
                        ? posix_resolve(process, target, true, &place, resolved)
                        : AETHER_NOT_FOUND;
    if (placement == AETHER_BUSY)
        result = AETHER_BUSY;
    else {
        if (placement == AETHER_OK)
            where = resolved;
        if (operation == AETHER_POSIX_MOUNT_NEW) {
            if (!target_named)
                result = AETHER_INVALID;
            else {
                result = type_named ? mount_filesystem(process, source, type,
                                                       where, flags, options)
                                    : AETHER_INVALID;
                if (result == AETHER_NOT_SUPPORTED && source_named) {
                    result = mount_device(source, where, flags);
                    /* A filesystem is reached by asking its service, and the
                     * service is started by init and may not be up yet: what
                     * this waits for is the service rather than an answer. */
                    service = result == AETHER_BUSY;
                    /* The service is asked about by its name rather than by a
                     * path, so nothing of what the client holds is needed to
                     * ask again -- and letting go of it here leaves other
                     * requests, which need it for their own paths, free to run
                     * while this waits. */
                    if (service)
                        posix_fsclient_finish();
                }
            }
        } else if (operation == AETHER_POSIX_MOUNT_REMOUNT)
            /* The one operation with no source and no type: what it names is
             * the mount that is already there, and everything else about it is
             * what stays. */
            result = target_named && !source_named && !type_named
                         ? posix_vfs_remount(where, (uint32_t)flags)
                         : AETHER_INVALID;
        else if (operation == AETHER_POSIX_MOUNT_UNMOUNT) {
            result = !source_named && target_named && !type_named
                         ? posix_vfs_unmount(where, (uint32_t)flags)
                         : AETHER_INVALID;
        } else if (source_named && target_named && !type_named) {
            char resolved_source[AETHER_POSIX_PATH_MAX];
            result =
                posix_resolve(process, source, true, &place, resolved_source);
            if (result == AETHER_OK)
                result = operation == AETHER_POSIX_MOUNT_MOVE
                             ? posix_vfs_move_mount(resolved_source, where)
                             : posix_vfs_bind_mount(resolved_source, where);
            /* A move is the one of the two that leaves names behind: what was
             * below the old name is below the new one now, and every process
             * that had written one of those names down has to be told. */
            if (result == AETHER_OK && operation == AETHER_POSIX_MOUNT_MOVE)
                posix_repath_processes(resolved_source, where);
        } else
            result = AETHER_INVALID;
    }
    int unmapped = aether_unmap(0, (uint64_t)window, size);
    if (unmapped != AETHER_OK)
        return unmapped;
    /* A filesystem a driver serves is reached by asking its service, and the
     * service is started by init and may not be up yet. */
    if (result == AETHER_BUSY && process->reply != 0) {
        process->request->mount_waiting = true;
        process->request->mount_service = service;
        process->request->mount_completion = *completion;
        return AETHER_OK;
    }
    /* The root is what the initramfs was for, so the memory it was served from
     * is given up as soon as something else is mounted there -- by any request,
     * not by a particular one. */
    if (result == AETHER_OK && image_mapping != 0 &&
        !posix_vfs_image_is_root()) {
        release_initramfs();
    }
    return result;
}

/* These IPC requests carry the scalar arguments needed to apply the same
 * policy to a libc call as to a Linux syscall instruction. */
static bool seccomp_denied(struct posix_process *process,
                           const struct aether_posix_control *control,
                           int *result) {
#if defined(__x86_64__)
    const uint32_t architecture = 0xc000003eU;
    const uint32_t fchmod_number = 91, socket_number = 41,
                   socketpair_number = 53;
#elif defined(__aarch64__)
    const uint32_t architecture = 0xc00000b7U;
    const uint32_t fchmod_number = 52, socket_number = 198,
                   socketpair_number = 199;
#elif defined(__riscv)
    const uint32_t architecture =
        __riscv_xlen == 64 ? 0xc00000f3U : 0x400000f3U;
    const uint32_t fchmod_number = 52, socket_number = 198,
                   socketpair_number = 199;
#endif
    const uint64_t *arguments = control->arguments;
    uint64_t linux_arguments[6] = {0};
    uint32_t number;
    switch (control->operation) {
    case AETHER_POSIX_FCHMOD:
        number = fchmod_number;
        linux_arguments[0] = (uint32_t)arguments[0];
        linux_arguments[1] = (uint32_t)arguments[1];
        break;
    case AETHER_POSIX_SOCKET:
    case AETHER_POSIX_SOCKETPAIR:
        number = control->operation == AETHER_POSIX_SOCKET ? socket_number
                                                           : socketpair_number;
        linux_arguments[0] = (uint32_t)arguments[2];
        linux_arguments[1] = (uint32_t)arguments[3];
        if ((arguments[0] & AETHER_POSIX_NONBLOCK) != 0)
            linux_arguments[1] |= 00004000U;
        if ((arguments[1] & AETHER_POSIX_FD_CLOEXEC) != 0)
            linux_arguments[1] |= 02000000U;
        linux_arguments[2] = (uint32_t)arguments[4];
        break;
    default:
        return false;
    }
    int64_t action = aether_call6(AETHER_SYS_SECCOMP, AETHER_SECCOMP_EVALUATE,
                                  process->thread, (uintptr_t)linux_arguments,
                                  number, architecture, 0);
    if (action < 0) {
        *result = (int)action;
        return true;
    }
    switch ((uint32_t)action & 0xffff0000U) {
    case AETHER_SECCOMP_RET_ALLOW:
    case AETHER_SECCOMP_RET_LOG:
        return false;
    case AETHER_SECCOMP_RET_ERRNO: {
        uint32_t error = (uint32_t)action & 0xffffU;
        if (error > AETHER_SECCOMP_ERRNO_MAX)
            error = AETHER_SECCOMP_ERRNO_MAX;
        *result = error != 0 ? -AETHER_POSIX_SECCOMP_ERRNO_BASE - (int)error
                             : AETHER_OK;
        break;
    }
    default:
        *result = AETHER_POSIX_PERMISSION;
        break;
    }
    return true;
}

static void dispatch(struct posix_request *request,
                     const struct aether_completion *completion,
                     aether_handle_t capability) {
    struct posix_process *process = request->process;
    /* The request is the record the pool handed out and not a fresh one: a
     * request that is run again after a wait comes back here with the frame it
     * arrived on, and asks the same question of a world that may have moved on.
     */
    request->completion = *completion;
    request->capability = capability;
    process->request = request;
    if (completion->sender_thread == 0 ||
        !posix_sender_matches(process, completion->sender_program)) {
        posix_request_end(request);
        return;
    }
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION};
    if (completion->control_length == sizeof(control))
        memcpy(&control, completion->control, sizeof(control));
    uint64_t *arguments = control.arguments;
    int result = AETHER_INVALID;
    unsigned int used = 0;
    switch (control.operation) {
    case AETHER_POSIX_WAIT:
    case AETHER_POSIX_FD_CDEV:
    case AETHER_POSIX_FD_SETFD:
    case AETHER_POSIX_FD_SETFL:
    case AETHER_POSIX_SETPGID:
    case AETHER_POSIX_FD_DATA:
    case AETHER_POSIX_FORK:
    case AETHER_POSIX_PIPE:
    case AETHER_POSIX_SOCKETPAIR:
        used = 5;
        break;
    case AETHER_POSIX_CLONE:
    case AETHER_POSIX_GETPRIORITY:
        used = 2;
        break;
    case AETHER_POSIX_SETPRIORITY:
    case AETHER_POSIX_PATH_ACCESS:
        used = 3;
        break;
    case AETHER_POSIX_SETSOCKOPT:
    case AETHER_POSIX_GETSOCKOPT:
        used = 3;
        break;
    /* A descriptor, which of the three things a memfd may be asked, and what
     * that question carries -- which is the seals for one of them and nothing
     * for the other two. */
    case AETHER_POSIX_MEMFD:
        used = 3;
        break;
    /* Attribute requests use the fourth slot for the path or fd selector. */
    case AETHER_POSIX_SETXATTR:
    case AETHER_POSIX_GETXATTR:
    case AETHER_POSIX_LISTXATTR:
    case AETHER_POSIX_REMOVEXATTR:
        used = 4;
        break;
    /* A descriptor and which way of it the caller is asking about. */
    case AETHER_POSIX_STREAM_RING:
        used = 2;
        break;
    case AETHER_POSIX_POLL_STATE:
        used = 1;
        break;
    /* A watch is made with the number of members its area holds, and given
     * back by its number; a set is put to a watch by its number alone. */
    case AETHER_POSIX_POLL_WATCH:
        used = 2;
        break;
    case AETHER_POSIX_POLL_SET:
        used = 1;
        break;
    /* The offset of the handle within the request's memory, the flags, the size
     * the caller's handle buffer has, and whether this is the call that asks
     * how much room would be needed rather than the one that asks for the
     * handle. */
    case AETHER_POSIX_NAME_TO_HANDLE:
        used = 4;
        break;
    /* A send carries the flags of the call as well, in the sixth slot: the
     * fifth is the length of a name an addressed send is going to, and the two
     * are different things that both have to travel. */
    case AETHER_POSIX_SEND_MESSAGE:
    case AETHER_POSIX_SENDFILE:
    case AETHER_POSIX_RECORD_LOCK:
        used = 6;
        break;
    case AETHER_POSIX_RECEIVE_MESSAGE:
        used = 5;
        break;
    case AETHER_POSIX_POLL_CONSUME:
    case AETHER_POSIX_POLL_FD:
    /* A descriptor and a direction, and nothing else: the socket is already
     * connected to whatever it is connected to, so there is no name to carry
     * and nothing to resolve. */
    case AETHER_POSIX_SHUTDOWN:
    /* A descriptor and the flags saying which locks are being asked for. */
    case AETHER_POSIX_FLOCK:
    /* The flags a memfd is made with, and the process a pidfd is to watch --
     * one number either way, and the name of the memfd travels as the memory of
     * the request rather than as an argument. */
    case AETHER_POSIX_MEMFD_CREATE:
    case AETHER_POSIX_PIDFD_OPEN:
    case AETHER_POSIX_EVENTFD_CREATE:
    case AETHER_POSIX_EVENTFD_MEMORY:
        used = 2;
        break;
    case AETHER_POSIX_MEMFD_ADOPT:
        used = 2;
        break;
    case AETHER_POSIX_MAP_FILE:
        used = 5;
        break;
    case AETHER_POSIX_MAP_FILE_SYNC:
        used = 3;
        break;
    case AETHER_POSIX_DEATH_SIGNAL:
        used = 1;
        break;
    case AETHER_POSIX_SPAWN_IMAGE:
    case AETHER_POSIX_READ_DIRECTORY:
    case AETHER_POSIX_PATH_STAT:
        used = 2;
        break;
    case AETHER_POSIX_FD_GET:
    case AETHER_POSIX_CLONE_READY:
    case AETHER_POSIX_FD_CLOSE:
    case AETHER_POSIX_FD_STATFS:
    case AETHER_POSIX_FD_PATH:
    case AETHER_POSIX_UMASK:
    case AETHER_POSIX_GETPGID:
    case AETHER_POSIX_GETSID:
    case AETHER_POSIX_GETRLIMIT:
    case AETHER_POSIX_FD_STAMP:
        used = 1;
        break;
    /* Which identity is being asked about, and the three numbers the two forms
     * of the request are made of. */
    case AETHER_POSIX_UID:
    case AETHER_POSIX_GID:
    case AETHER_POSIX_CAPABILITY:
    case AETHER_POSIX_SCHEDULER:
        used = 4;
        break;
    case AETHER_POSIX_PRCTL:
        used = 5;
        break;
    case AETHER_POSIX_GROUPS:
        used = 2;
        break;
    case AETHER_POSIX_MOUNT:
        used = 2;
        break;
    case AETHER_POSIX_SETRLIMIT:
        used = 3;
        break;
    case AETHER_POSIX_FCHDIR:
        used = 2;
        break;
    case AETHER_POSIX_FD_SEEK:
    case AETHER_POSIX_FD_READ:
        used = 3;
        break;
    case AETHER_POSIX_FD_READAHEAD:
    case AETHER_POSIX_FD_READ_DATA:
    case AETHER_POSIX_FD_WRITE_DATA:
        used = 4;
        break;
    /* The descriptor, the object it names, how much room the caller gave for
     * the answer, and the request as the caller spelled it -- the shape
     * `FD_READ_DATA` has with the request in place of a position. */
    case AETHER_POSIX_FD_IOCTL:
        used = 4;
        break;
    case AETHER_POSIX_MKDIR:
    case AETHER_POSIX_UNLINK:
    case AETHER_POSIX_READLINK:
    case AETHER_POSIX_SYMLINK:
    case AETHER_POSIX_RENAME:
    case AETHER_POSIX_LINK:
        used = 2;
        break;
    case AETHER_POSIX_TRUNCATE:
        used = 2;
        break;
    case AETHER_POSIX_FTRUNCATE:
        used = 2;
        break;
    case AETHER_POSIX_CHMOD:
    case AETHER_POSIX_FCHMOD:
        used = 2;
        break;
    case AETHER_POSIX_CHOWN:
        used = 4;
        break;
    case AETHER_POSIX_FSYNC:
        used = 1;
        break;
    case AETHER_POSIX_MKNOD:
        used = 3;
        break;
    case AETHER_POSIX_UTIMENSAT:
        used = 6;
        break;
    case AETHER_POSIX_GETITIMER:
    case AETHER_POSIX_SETITIMER:
    case AETHER_POSIX_UNSHARE:
    /* The timer a program made for itself, and the four calls that are about
     * one: the number naming it is the whole of what any of them is told, and
     * the one that makes it is told the signal it is to send in that same slot.
     */
    case AETHER_POSIX_TIMER_CREATE:
    case AETHER_POSIX_TIMER_SETTIME:
    case AETHER_POSIX_TIMER_GETTIME:
    case AETHER_POSIX_TIMER_DELETE:
    case AETHER_POSIX_TIMER_GETOVERRUN:
    case AETHER_POSIX_PCI_OPEN_BAR:
        used = 1;
        break;
    case AETHER_POSIX_FD_INSTALL:
    case AETHER_POSIX_FD_DUP:
    case AETHER_POSIX_TERMINAL:
        used = 4;
        break;
    case AETHER_POSIX_VT:
        used = arguments[0] == AETHER_POSIX_VT_SET_SWITCH ? 6 : 3;
        break;
    case AETHER_POSIX_OPEN:
        used = 5;
        break;
    case AETHER_POSIX_SOCKET:
        used = 5;
        break;
    case AETHER_POSIX_SOCKET_BIND:
        used = 1;
        break;
    case AETHER_POSIX_SOCKET_BIND_ADDRESS:
    case AETHER_POSIX_SOCKET_CONNECT_ADDRESS:
        used = capability == 0 ? 6 : 1;
        break;
    case AETHER_POSIX_SOCKET_LISTEN:
    case AETHER_POSIX_SOCKET_CONNECT:
    case AETHER_POSIX_SOCKET_ADDRESS:
        used = 2;
        break;
    case AETHER_POSIX_SOCKET_ACCEPT:
        used = 4;
        break;
    /* An instance's flags, or the instance and what is being watched for. */
    case AETHER_POSIX_INOTIFY_CREATE:
    case AETHER_POSIX_INOTIFY_ADD_WATCH:
    case AETHER_POSIX_INOTIFY_RM_WATCH:
        used = 2;
        break;
    default:
        break;
    }
    /* `THREAD` is in the list for the same reason `BIND` is and not for the
     * reason the rest are: what it carries is a handle, not memory. */
    bool carries = control.operation == AETHER_POSIX_BIND ||
                   control.operation == AETHER_POSIX_THREAD ||
                   control.operation == AETHER_POSIX_CLONE ||
                   control.operation == AETHER_POSIX_SPAWN ||
                   control.operation == AETHER_POSIX_SPAWN_IMAGE ||
                   control.operation == AETHER_POSIX_EXEC ||
                   control.operation == AETHER_POSIX_OPEN ||
                   control.operation == AETHER_POSIX_PATH_STAT ||
                   control.operation == AETHER_POSIX_PATH_ACCESS ||
                   control.operation == AETHER_POSIX_PATH_STATFS ||
                   control.operation == AETHER_POSIX_CHDIR ||
                   control.operation == AETHER_POSIX_CHROOT ||
                   control.operation == AETHER_POSIX_GETCWD ||
                   control.operation == AETHER_POSIX_FD_PATH ||
                   control.operation == AETHER_POSIX_MKDIR ||
                   control.operation == AETHER_POSIX_UNLINK ||
                   control.operation == AETHER_POSIX_READLINK ||
                   control.operation == AETHER_POSIX_SYMLINK ||
                   control.operation == AETHER_POSIX_RENAME ||
                   control.operation == AETHER_POSIX_LINK ||
                   control.operation == AETHER_POSIX_TRUNCATE ||
                   control.operation == AETHER_POSIX_MKNOD ||
                   control.operation == AETHER_POSIX_UTIMENSAT ||
                   control.operation == AETHER_POSIX_GETITIMER ||
                   control.operation == AETHER_POSIX_SETITIMER ||
                   control.operation == AETHER_POSIX_TIMER_SETTIME ||
                   control.operation == AETHER_POSIX_TIMER_GETTIME ||
                   control.operation == AETHER_POSIX_CHMOD ||
                   control.operation == AETHER_POSIX_FCHMOD ||
                   control.operation == AETHER_POSIX_CHOWN ||
                   control.operation == AETHER_POSIX_SETSOCKOPT ||
                   control.operation == AETHER_POSIX_GETSOCKOPT ||
                   control.operation == AETHER_POSIX_FD_READ_DATA ||
                   control.operation == AETHER_POSIX_FD_WRITE_DATA ||
                   control.operation == AETHER_POSIX_FD_IOCTL ||
                   control.operation == AETHER_POSIX_READ_DIRECTORY ||
                   control.operation == AETHER_POSIX_MOUNT ||
                   control.operation == AETHER_POSIX_SEND_MESSAGE ||
                   control.operation == AETHER_POSIX_RECEIVE_MESSAGE ||
                   control.operation == AETHER_POSIX_SOCKET_BIND ||
                   control.operation == AETHER_POSIX_SOCKET_BIND_ADDRESS ||
                   control.operation == AETHER_POSIX_SOCKET_CONNECT ||
                   control.operation == AETHER_POSIX_SOCKET_CONNECT_ADDRESS ||
                   control.operation == AETHER_POSIX_SOCKET_ADDRESS ||
                   control.operation == AETHER_POSIX_INOTIFY_ADD_WATCH ||
                   control.operation == AETHER_POSIX_SETXATTR ||
                   control.operation == AETHER_POSIX_GETXATTR ||
                   control.operation == AETHER_POSIX_LISTXATTR ||
                   control.operation == AETHER_POSIX_REMOVEXATTR ||
                   control.operation == AETHER_POSIX_NAME_TO_HANDLE ||
                   control.operation == AETHER_POSIX_MEMFD_CREATE ||
                   control.operation == AETHER_POSIX_MEMFD_ADOPT ||
                   control.operation == AETHER_POSIX_GROUPS ||
                   control.operation == AETHER_POSIX_FD_INSTALL ||
                   control.operation == AETHER_POSIX_FD_CDEV ||
                   control.operation == AETHER_POSIX_WIFI_REGISTER;
    if (completion->control_length != sizeof(control) ||
        !arguments_valid(&control, used) || (!carries && capability != 0))
        goto finish;
    if (seccomp_denied(process, &control, &result))
        goto finish;
    if (control.operation == AETHER_POSIX_BIND) {
        if (completion->flags != AETHER_COMPLETION_CHANNEL ||
            process->reply != 0)
            goto finish;
        process->reply = capability;
        request->capability = 0;
        capability = 0;
        request->response.capability = process->channel;
        request->response.rights = AMBUS_CHANNEL_RIGHTS;
        result = AETHER_OK;
        goto finish;
    }
    if (control.operation == AETHER_POSIX_CLONE_READY) {
        result = posix_clone_ready(process, (int64_t)arguments[0]);
        goto finish;
    }
    if (process->reply == 0 || process->state != AETHER_POSIX_RUNNING)
        goto finish;
    /* The thread handle a program that connected hands over, and the one
     * request that is about the record rather than about the program's work;
     * see the note on `AETHER_POSIX_THREAD`. */
    if (control.operation == AETHER_POSIX_THREAD) {
        /* All this can be asked of the request itself is that it carried
         * something. */
        result = AETHER_OK;
        if (capability == 0 || completion->flags != AETHER_COMPLETION_CHANNEL)
            result = AETHER_INVALID;
        else if (process->thread != 0)
            result = AETHER_EXISTS;
        else {
            process->thread = capability;
            request->capability = 0;
            capability = 0;
        }
        goto finish;
    }
    if (control.operation != AETHER_POSIX_WAIT &&
        control.operation != AETHER_POSIX_FORK &&
        control.operation != AETHER_POSIX_CLONE &&
        control.operation != AETHER_POSIX_FD_SEEK && used > 0 &&
        arguments[0] > UINT32_MAX)
        goto finish;
    switch (control.operation) {
    case AETHER_POSIX_CONTROL:
        result = posix_control_open(process);
        if (result == AETHER_OK) {
            request->response.capability = process->control_channel;
            request->response.rights = AMBUS_CHANNEL_RIGHTS;
        }
        break;
    case AETHER_POSIX_UNSHARE:
        if (arguments[0] > UINT32_MAX)
            break;
        /* The process server owns the process-wide state. */
        if ((arguments[0] & ~(uint64_t)(0x200U | 0x400U | 0x800U)) != 0)
            result =
                (arguments[0] & 0x20000U) != 0 ? AETHER_DENIED : AETHER_INVALID;
        else
            result = AETHER_OK;
        break;
    case AETHER_POSIX_GETITIMER:
    case AETHER_POSIX_SETITIMER:
        result = posix_signal_timer_request(process, &control, capability,
                                            completion, page_size);
        break;
    case AETHER_POSIX_TIMER_CREATE:
    case AETHER_POSIX_TIMER_SETTIME:
    case AETHER_POSIX_TIMER_GETTIME:
    case AETHER_POSIX_TIMER_DELETE:
    case AETHER_POSIX_TIMER_GETOVERRUN:
        result = posix_signal_named_timer_request(process, &control, capability,
                                                  completion, page_size);
        break;
    case AETHER_POSIX_PIPE:
    case AETHER_POSIX_SOCKETPAIR: {
        uint32_t descriptors[2];
        if (arguments[1] > UINT32_MAX || arguments[2] > UINT32_MAX ||
            arguments[3] > UINT32_MAX || arguments[4] > UINT32_MAX)
            break;
        result =
            control.operation == AETHER_POSIX_PIPE
                ? posix_pipe_create(process, (uint32_t)arguments[0],
                                    (uint32_t)arguments[1], descriptors)
                : posix_socketpair_create(
                      process, (uint32_t)arguments[0], (uint32_t)arguments[1],
                      (uint32_t)arguments[2], (uint32_t)arguments[3],
                      (uint32_t)arguments[4], descriptors);
        if (result == AETHER_OK) {
            arguments[0] = descriptors[0];
            arguments[1] = descriptors[1];
        }
        break;
    }
    /* A socket's options are answered from the descriptor and the memory the
     * request carries, so this is the one file-shaped call that never reaches a
     * file: it is handled here rather than in `dispatch_file`, which exists to
     * park a request the filesystem has not answered yet, and there is nothing
     * here to wait for. */
    case AETHER_POSIX_SETSOCKOPT:
    case AETHER_POSIX_GETSOCKOPT:
        result = posix_socket_request(process, &control, capability, completion,
                                      page_size);
        break;
    /* A bind whose address is a structure rather than a name, which is why it
     * is here and not in `dispatch_file`: there is no path for the filesystem
     * to resolve and nothing to wait for, so the address goes straight to the
     * socket the way an option's value does. */
    case AETHER_POSIX_SOCKET_BIND_ADDRESS:
        result = posix_socket_bind_address(process, &control, capability,
                                           completion, page_size);
        break;
    /* And the other half of it, which travels the same way and for the same
     * reason: an address that is a structure is reached by the family that
     * knows what its bytes mean, not by anything the file layer could do with
     * them. */
    case AETHER_POSIX_SOCKET_CONNECT_ADDRESS:
        result = posix_socket_connect_address(process, &control, capability,
                                              completion, page_size);
        if (result == AETHER_BUSY) {
            request->message_waiting = true;
            request->message_completion = *completion;
            return;
        }
        break;
    case AETHER_POSIX_SOCKET:
        if (arguments[0] <= UINT32_MAX && arguments[1] <= UINT32_MAX &&
            arguments[2] <= UINT32_MAX && arguments[3] <= UINT32_MAX &&
            arguments[4] <= UINT32_MAX) {
            result = posix_socket_create(
                process, (uint32_t)arguments[0], (uint32_t)arguments[1],
                (uint32_t)arguments[2], (uint32_t)arguments[3],
                (uint32_t)arguments[4]);
            if (result >= 0) {
                arguments[0] = (uint64_t)result;
                result = AETHER_OK;
            }
        }
        break;
    /* Making an instance is making a descriptor, and the descriptor is the
     * stream the server will write into: what comes back is the reading end of
     * it, and nothing else in the request has to be answered. */
    case AETHER_POSIX_INOTIFY_CREATE: {
        if (arguments[0] > AETHER_POSIX_NONBLOCK ||
            arguments[1] > AETHER_POSIX_FD_CLOEXEC)
            break;
        uint32_t instance = 0;
        result = posix_inotify_create(process, (uint32_t)arguments[0],
                                      (uint32_t)arguments[1], &instance);
        if (result == AETHER_OK)
            arguments[0] = instance;
        break;
    }
    /* Stopping a watch needs no path, so it is answered here rather than
     * waiting for a filesystem to be free. */
    case AETHER_POSIX_INOTIFY_RM_WATCH: {
        struct posix_inotify *instance =
            posix_inotify_instance(process, arguments[0]);
        if (instance == NULL)
            result = AETHER_BAD_HANDLE;
        else
            result = posix_inotify_forget(instance, arguments[1]);
        posix_inotify_release(instance);
        break;
    }
    case AETHER_POSIX_SHUTDOWN:
        if (arguments[1] <= UINT32_MAX)
            result = posix_socket_shutdown(process, arguments[0],
                                           (uint32_t)arguments[1]);
        break;
    case AETHER_POSIX_SOCKET_LISTEN:
        if (arguments[1] <= UINT32_MAX)
            result = posix_socket_listen(process, arguments[0],
                                         (uint32_t)arguments[1]);
        break;
    case AETHER_POSIX_SOCKET_ACCEPT: {
        if (arguments[1] > UINT32_MAX || arguments[2] > UINT32_MAX ||
            arguments[3] > 1)
            break;
        bool address_wanted = arguments[3] != 0;
        uint32_t accepted = 0;
        uint32_t peer = 0;
        result = posix_socket_accept(
            process, arguments[0], (uint32_t)arguments[1],
            (uint32_t)arguments[2], &accepted, &peer, completion);
        /* An accept with no connection waiting waits for one, and answers its
         * client then. */
        if (request->accept_waiting)
            return;
        if (result == AETHER_OK) {
            arguments[0] = accepted;
            arguments[1] = peer;
            if (address_wanted) {
                struct aether_posix_control address = {
                    .arguments = {accepted, 1}};
                const struct aether_completion empty = {0};
                int named = posix_socket_address(process, &address, 0, &empty,
                                                 page_size);
                arguments[1] = named == AETHER_OK && address.arguments[1] != 0
                                   ? address.arguments[0]
                                   : 0;
                memcpy(&arguments[2], &address.arguments[2],
                       sizeof(address.arguments) - 2 * sizeof(uint64_t));
            }
        }
        break;
    }
    case AETHER_POSIX_SOCKET_ADDRESS:
        result = posix_socket_address(process, &control, capability, completion,
                                      page_size);
        break;
    case AETHER_POSIX_SEND_MESSAGE:
        /* Resolving a Unix socket name can need the filesystem service.
         * Wait for the lookup before treating a full inbox as backpressure. */
        if (posix_socket_send_resolves_name(process, arguments[0],
                                            arguments[4] != 0)) {
            result = dispatch_file(process, &control, capability, completion);
            if (request->file_waiting || request->file_deferred)
                return;
        } else {
            result = posix_pipe_send_message(process, &control, capability,
                                             completion, page_size);
        }
        /* A send with no room in the ring waits for the reader to make some,
         * and answers its client then. */
        if (request->room_waiting)
            return;
        break;
    case AETHER_POSIX_POLL_FD:
        result = posix_pipe_poll_fd(process, &control);
        break;
    case AETHER_POSIX_FD_STAMP:
        result = posix_files_stamp(process, &control);
        break;
    case AETHER_POSIX_RECEIVE_MESSAGE:
        result = posix_pipe_receive_message(process, &control, capability,
                                            completion, page_size);
        /* A receive with nothing to receive waits for another process to send,
         * and answers its client then. */
        if (request->message_waiting)
            return;
        break;
    case AETHER_POSIX_FORK:
        result = posix_clone_legacy_begin(process, arguments[0], arguments[1],
                                          completion->cookie);
        if (result == AETHER_OK)
            return;
        break;
    case AETHER_POSIX_CLONE:
        result = posix_clone_begin(process, arguments[0], arguments[1],
                                   capability, completion, completion->cookie);
        if (result == AETHER_OK)
            return;
        break;
    case AETHER_POSIX_VIEW:
        request->response.memory = process->view_memory;
        request->response.length = process->view_size;
        request->response.rights =
            AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP;
        arguments[0] = process->view_size;
        result = AETHER_OK;
        break;
    case AETHER_POSIX_SPAWN:
    case AETHER_POSIX_SPAWN_IMAGE:
    case AETHER_POSIX_EXEC: {
        result = dispatch_file(process, &control, capability, completion);
        if (request->file_waiting || request->file_deferred)
            return;
        /* An exec that was taken up answers its client later, when the program
         * it is replacing the process with is ready to run; the request it
         * arrived on is done with. */
        if (control.operation == AETHER_POSIX_EXEC && result == AETHER_OK) {
            (void)aether_destroy_handle(capability);
            request->capability = 0;
            return;
        }
        break;
    }
    case AETHER_POSIX_WAIT: {
        if ((arguments[1] &
             ~(uint64_t)(AETHER_POSIX_WNOHANG | AETHER_POSIX_WUNTRACED |
                         AETHER_POSIX_WCONTINUED | AETHER_POSIX_WNOWAIT |
                         AETHER_POSIX_WAIT_PIDFD | AETHER_POSIX_WAIT_NOEXIT |
                         AETHER_POSIX_WAIT_GROUP)) != 0 ||
            ((int64_t)arguments[0] < -INT32_MAX ||
             (int64_t)arguments[0] > INT32_MAX))
            break;
        int64_t pid = (int64_t)arguments[0];
        uint32_t flags = (uint32_t)arguments[1];
        if ((flags & AETHER_POSIX_WAIT_GROUP) != 0 &&
            (pid < 0 || (flags & AETHER_POSIX_WAIT_PIDFD) != 0))
            break;
        if ((flags & AETHER_POSIX_WAIT_PIDFD) != 0) {
            if (pid < 0 || pid >= (int64_t)AETHER_POSIX_FD_LIMIT) {
                result = AETHER_BAD_HANDLE;
                break;
            }
            const struct posix_description *watched =
                process->descriptors[pid].description;
            if (watched == NULL || watched->kind != POSIX_DESCRIPTION_PIDFD) {
                result = AETHER_BAD_HANDLE;
                break;
            }
            pid = (int64_t)watched->pidfd;
            flags &= ~(uint32_t)AETHER_POSIX_WAIT_PIDFD;
        }
        if (!wait_child(process, pid, flags, &control, &result)) {
            if (process->wait_cancelled &&
                process->cancel_cookie == completion->cookie) {
                process->wait_cancelled = false;
                result = AETHER_INTERRUPTED;
                break;
            }
            posix_request_park(request, true);
            request->wait_pid = pid;
            request->wait_flags = flags;
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            request->capability = 0;
            return;
        }
        break;
    }
    case AETHER_POSIX_EXIT:
        /* A program the server started leaves by exiting: it made itself, and
         * the server finds out from the kernel the way it finds out about any
         * other thread that has stopped. */
        if (process->connected) {
            process->disconnecting = true;
            result = AETHER_OK;
        } else {
            result = AETHER_NOT_SUPPORTED;
        }
        break;
    case AETHER_POSIX_FD_INSTALL:
        if (completion->flags != AETHER_COMPLETION_CHANNEL ||
            arguments[1] > UINT32_MAX || arguments[3] > UINT32_MAX)
            break;
        result = posix_install(process, (uint32_t)arguments[0], capability,
                               arguments[2], (uint32_t)arguments[1],
                               (uint32_t)arguments[3]);
        if (result >= 0) {
            arguments[0] = (uint64_t)result;
            result = AETHER_OK;
        }
        break;
    case AETHER_POSIX_WIFI_REGISTER: {
        if (!posix_capable(process, AETHER_POSIX_CAP_NET_ADMIN)) {
            result = AETHER_POSIX_PERMISSION;
            break;
        }
        if (!capability || completion->flags != AETHER_COMPLETION_CHANNEL)
            break;
        int64_t channel =
            posix_inet_wifi_register(completion->sender_program, capability);
        if (channel < 0) {
            result = (int)channel;
            break;
        }
        request->response_owned = request->response.capability =
            (aether_handle_t)channel;
        request->response.rights = AETHER_RIGHT_WRITE;
        result = AETHER_OK;
        break;
    }
    case AETHER_POSIX_PCI_OPEN_BAR: {
        if (!posix_capable(process, AETHER_POSIX_CAP_SYS_RAWIO)) {
            result = AETHER_POSIX_PERMISSION;
            break;
        }
        int64_t bar = posix_pci_open(boot->devices, arguments[0],
                                     &request->response.length);
        if (bar < 0) {
            result = (int)bar;
            break;
        }
        request->response_owned = request->response.capability =
            (aether_handle_t)bar;
        request->response.rights =
            AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP |
            AETHER_RIGHT_MANAGE | AETHER_RIGHT_INSPECT |
            AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER;
        result = AETHER_OK;
        break;
    }
    case AETHER_POSIX_NET_LINK_ENDPOINT: {
        if (!posix_capable(process, AETHER_POSIX_CAP_NET_ADMIN)) {
            result = AETHER_POSIX_PERMISSION;
            break;
        }
        int64_t channel = boot->management ? ambus_resolve(boot->management,
                                                           AETHER_LINK_SERVICE,
                                                           UINT64_C(20000000))
                                           : AETHER_NOT_FOUND;
        if (channel < 0) {
            result = (int)channel;
            break;
        }
        request->response_owned = request->response.capability =
            (aether_handle_t)channel;
        request->response.rights = AETHER_RIGHT_WRITE;
        result = AETHER_OK;
        break;
    }
    case AETHER_POSIX_FD_GET: {
        uint32_t descriptor = (uint32_t)arguments[0];
        if (descriptor >= AETHER_POSIX_FD_LIMIT ||
            process->descriptors[descriptor].description == NULL) {
            result = AETHER_BAD_HANDLE;
            break;
        }
        struct posix_description *description =
            process->descriptors[descriptor].description;
        if (description->file) {
            result = AETHER_NOT_SUPPORTED;
            break;
        }
        request->response.capability = description->channel;
        request->response.rights = AMBUS_CHANNEL_RIGHTS;
        arguments[1] = description->identifier;
        arguments[2] = description->offset;
        arguments[3] = description->status;
        arguments[4] = description->inode;
        arguments[5] = process->descriptors[descriptor].flags;
        result = AETHER_OK;
        break;
    }
    case AETHER_POSIX_FD_CLOSE:
        if (arguments[0] < AETHER_POSIX_FD_LIMIT &&
            process->descriptors[arguments[0]].description != NULL)
            arguments[1] =
                process->descriptors[arguments[0]].description->identifier;
        result = posix_close_fd(process, (uint32_t)arguments[0]);
        break;
    case AETHER_POSIX_FD_CDEV:
        if (capability == 0 || completion->flags == AETHER_COMPLETION_CHANNEL) {
            result =
                posix_fd_cdev(process, arguments[0], arguments[1], capability);
            capability = request->capability;
            if (result == AETHER_OK)
                arguments[0] = process->descriptors[arguments[0]]
                                   .description->entry.device;
        }
        break;
    case AETHER_POSIX_FD_DUP: {
        if (arguments[1] > UINT32_MAX || arguments[2] > 1 ||
            arguments[3] > UINT32_MAX)
            break;
        uint64_t replaced = 0;
        if (arguments[2] != 0 && arguments[0] != arguments[1] &&
            arguments[1] < AETHER_POSIX_FD_LIMIT &&
            process->descriptors[arguments[1]].description != NULL)
            replaced =
                process->descriptors[arguments[1]].description->identifier;
        result = posix_duplicate_fd(process, (uint32_t)arguments[0],
                                    (uint32_t)arguments[1], arguments[2] != 0,
                                    (uint32_t)arguments[3]);
        if (result >= 0) {
            arguments[0] = (uint64_t)result;
            arguments[1] = replaced;
            result = AETHER_OK;
        }
        break;
    }
    case AETHER_POSIX_FD_SETFD:
        if (arguments[1] <= UINT32_MAX)
            result = posix_set_fd_flags(process, (uint32_t)arguments[0],
                                        (uint32_t)arguments[1]);
        break;
    case AETHER_POSIX_FD_SETFL:
        if (arguments[1] <= UINT32_MAX)
            result = posix_set_status(process, (uint32_t)arguments[0],
                                      (uint32_t)arguments[1]);
        break;
    case AETHER_POSIX_SETPGID:
        if (arguments[0] <= INT32_MAX && arguments[1] <= INT32_MAX)
            result = posix_setpgid(process, (uint32_t)arguments[0],
                                   (uint32_t)arguments[1]);
        break;
    case AETHER_POSIX_GETPGID:
    case AETHER_POSIX_GETSID: {
        if (arguments[0] > INT32_MAX) {
            result = AETHER_POSIX_NO_PROCESS;
            break;
        }
        int64_t identity =
            posix_group_identity(process, (uint32_t)arguments[0],
                                 control.operation == AETHER_POSIX_GETSID);
        result = identity < 0 ? (int)identity : AETHER_OK;
        arguments[0] = identity < 0 ? 0 : (uint64_t)identity;
        break;
    }
    case AETHER_POSIX_TERMINAL:
        result = arguments[1] == AETHER_POSIX_TERMINAL_SET_GROUP &&
                         arguments[3] != completion->sender_thread
                     ? AETHER_DENIED
                     : posix_terminal_request(process, &control);
        break;
    case AETHER_POSIX_VT: {
        uint32_t wait_for = 0;
        result = posix_vt_request(process, &control, &wait_for);
        if (result == AETHER_OK && wait_for != 0) {
            request->vt_waiting = true;
            request->vt_wait_number = wait_for;
            return;
        }
        break;
    }
    case AETHER_POSIX_SETSID: {
        int64_t sid = posix_setsid(process);
        result = sid < 0 ? (int)sid : AETHER_OK;
        arguments[0] = sid < 0 ? 0 : (uint64_t)sid;
        break;
    }
    case AETHER_POSIX_MOUNT: {
        /* A mount names its place by reading paths, and reading a path is a
         * call into the filesystem that holds it -- which for the one on the
         * disk is a call over the bus. */
        {
        }
        int begun = posix_fsclient_begin(request->identifier);
        {
        }
        if (begun == AETHER_BUSY && process->reply != 0) {
            request->mount_waiting = true;
            request->mount_service = false;
            request->mount_completion = *completion;
            return;
        }
        if (begun != AETHER_OK)
            result = begun;
        else {
            result = mount_request(process, &control, capability, completion);
            /* A mount that is waiting answers its client later, when what it
             * waits for is there. */
            if (request->mount_waiting)
                return;
            posix_fsclient_finish();
        }
        break;
    }
    case AETHER_POSIX_UMASK:
        if (arguments[0] <= 0777) {
            arguments[0] = posix_set_umask(process, (uint32_t)arguments[0]);
            result = AETHER_OK;
        }
        break;
    case AETHER_POSIX_MAP_FILE:
        result = posix_map_file(process, &control);
        break;
    case AETHER_POSIX_DEATH_SIGNAL:
        if (arguments[0] <= AETHER_SIGNAL_LIMIT) {
            process->death_signal = (uint32_t)arguments[0];
            struct posix_process *parent =
                process->ppid != 0 ? posix_find(process->ppid) : NULL;
            if (process->death_signal != 0 &&
                (parent == NULL || parent->state != AETHER_POSIX_RUNNING))
                posix_signal_parent_died(process);
            result = AETHER_OK;
        }
        break;
    case AETHER_POSIX_UID:
        result = posix_credential_uid(process, &control);
        break;
    case AETHER_POSIX_CAPABILITY:
        result = posix_capability_request(process, &control);
        break;
    case AETHER_POSIX_PRCTL:
        result = posix_prctl_request(process, &control);
        break;
    case AETHER_POSIX_GID:
        result = posix_credential_gid(process, &control);
        break;
    case AETHER_POSIX_GROUPS:
        result =
            posix_credential_groups(process, &control, capability, completion);
        break;
    case AETHER_POSIX_GETRLIMIT:
        result = posix_rlimit_get(process, &control);
        break;
    case AETHER_POSIX_SETRLIMIT:
        result = posix_rlimit_set(process, &control);
        break;
    case AETHER_POSIX_SCHEDULER:
        result = posix_scheduler(process, &control, completion->sender_thread);
        break;
    case AETHER_POSIX_GETPRIORITY:
    case AETHER_POSIX_SETPRIORITY:
        result = posix_priority(process, &control);
        break;
    case AETHER_POSIX_FLOCK: {
        /* Which lock is being asked for is checked here, because a request that
         * names two kinds at once, or none, is not a request for anything. */
        if (arguments[0] >= AETHER_POSIX_FD_LIMIT) {
            result = AETHER_BAD_HANDLE;
            break;
        }
        uint64_t flags = arguments[1];
        uint64_t kind = flags & (AETHER_POSIX_LOCK_SH | AETHER_POSIX_LOCK_EX |
                                 AETHER_POSIX_LOCK_UN);
        if ((flags &
             ~(uint64_t)(AETHER_POSIX_LOCK_SH | AETHER_POSIX_LOCK_EX |
                         AETHER_POSIX_LOCK_NB | AETHER_POSIX_LOCK_UN)) != 0 ||
            (kind != AETHER_POSIX_LOCK_SH && kind != AETHER_POSIX_LOCK_EX &&
             kind != AETHER_POSIX_LOCK_UN))
            break;
        result = posix_flock(process, (uint32_t)arguments[0], flags);
        arguments[0] = 0;
        break;
    }
    case AETHER_POSIX_EVENTFD_CREATE:
        result = posix_eventfd_create(process, &control, page_size);
        break;
    case AETHER_POSIX_EVENTFD_MEMORY:
        result = posix_eventfd_memory(process, &control, page_size);
        break;
    case AETHER_POSIX_MEMFD_CREATE:
        /* The name is the request's memory and the two flags are the whole of
         * the arguments, so a bit that is not one of them is a request this
         * does not know how to answer. */
        if ((arguments[0] & ~(uint64_t)(AETHER_POSIX_MFD_CLOEXEC |
                                        AETHER_POSIX_MFD_ALLOW_SEALING |
                                        AETHER_POSIX_MFD_FS_CONTEXT)) != 0)
            break;
        result = posix_memfd_create(process, &control, capability, completion);
        break;
    case AETHER_POSIX_MEMFD_ADOPT:
        /* The capability is the memory to stand for rather than a name, and the
         * one argument is the same set of creation flags `MEMFD_CREATE` takes.
         */
        if (arguments[0] &
                ~(uint64_t)(AETHER_POSIX_MFD_CLOEXEC |
                            AETHER_POSIX_MFD_ALLOW_SEALING |
                            AETHER_POSIX_MFD_DMABUF | AETHER_POSIX_MFD_SYNC |
                            AETHER_POSIX_MFD_DMABUF_RDONLY) ||
            arguments[1] > UINT32_MAX)
            break;
        result = posix_memfd_adopt(process, &control, capability, completion);
        if (result == AETHER_OK) {
            /* The file took the memory as its own, so the request's claim on it
             * is given up here: the two holders would otherwise be this and the
             * file, and the one that is about to be dropped -- a request whose
             * answer has been sent -- would take the memory with it. */
            request->capability = 0;
            capability = 0;
        }
        break;
    case AETHER_POSIX_MEMFD:
        result = posix_memfd_request(process, &control);
        break;
    case AETHER_POSIX_STREAM_RING:
        result = posix_pipe_stream_ring(process, &control);
        break;
    case AETHER_POSIX_POLL_STATE:
        result = posix_sync_memory(process, &control, true);
        if (result == AETHER_NOT_SUPPORTED)
            result = posix_pidfd_poll_state(process, &control, page_size);
        if (result == AETHER_NOT_SUPPORTED)
            result = posix_socket_poll_state(process, &control, page_size);
        break;
    /* A watch is the server's keeping of a set of descriptors, and the answer
     * it works out for them. The set itself is in the area the two of them
     * share, so putting a new one is a number and nothing else. */
    case AETHER_POSIX_POLL_WATCH:
        result = posix_poll_watch_create(process, &control);
        break;
    case AETHER_POSIX_POLL_SET:
        result = posix_poll_watch_set(process, &control);
        break;
    case AETHER_POSIX_POLL_CONSUME:
        result = posix_file_poll_consume(process, &control);
        break;
    case AETHER_POSIX_PIDFD_OPEN: {
        /* A pidfd watches a process the server knows about, and the caller need
         * not be its parent -- any pid will do, which is what Linux does and
         * what a service manager watching the processes it did not start needs.
         */
        uint32_t pid = (uint32_t)arguments[0];
        if (posix_find(pid) == NULL) {
            result = AETHER_POSIX_NO_PROCESS;
            break;
        }
        /* What a caller may say about a pidfd at the moment it makes one is
         * that it should not outlive an exec, and that it should not block a
         * read of it -- and there is no read of one to block, so O_NONBLOCK is
         * accepted and means nothing. */
        int descriptor =
            posix_install_pidfd(process, pid, AETHER_POSIX_READ,
                                (arguments[1] & AETHER_POSIX_FD_CLOEXEC) != 0
                                    ? AETHER_POSIX_FD_CLOEXEC
                                    : 0);
        if (descriptor >= 0) {
            arguments[0] = (uint64_t)descriptor;
            result = AETHER_OK;
        } else {
            result = descriptor;
        }
        break;
    }
    default:
        if (file_operation(control.operation)) {
            result = dispatch_file(process, &control, capability, completion);
            if (request->file_waiting || request->file_deferred ||
                request->message_waiting)
                return;
            break;
        }
        result = AETHER_NOT_SUPPORTED;
        break;
    }
finish:
    /* The handle the request carried is this build's to let go of: it has been
     * answered, and an answer that is waiting to be sent needs the client's
     * memory no longer. */
    if (capability != 0) {
        (void)aether_destroy_handle(capability);
        request->capability = 0;
    }
    if (process->reply != 0) {
        posix_response(process, &control, result, completion->cookie);
        return;
    }
    /* A request that is answered while the process has no reply channel is a
     * question with nobody to answer: the answer would be built and then
     * offered to a channel that is not there. */
    posix_request_end(request);
}

static void accept_root(const struct aether_completion *completion,
                        aether_handle_t reply) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_CONNECT};
    if (completion->flags != AETHER_COMPLETION_CHANNEL) {
        if (reply != 0)
            (void)aether_destroy_handle(reply);
        return;
    }
    int result = AETHER_INVALID;
    if (completion->control_length == sizeof(control)) {
        memcpy(&control, completion->control, sizeof(control));
        if (arguments_valid(&control, 0) &&
            control.operation == AETHER_POSIX_CONNECT &&
            completion->sender_thread != 0 && completion->sender_program != 0) {
            result = AETHER_EXISTS;
            struct posix_process *process =
                posix_find_sender(completion->sender_program) == NULL
                    ? posix_create(NULL, 0, &result)
                    : NULL;
            if (process != NULL) {
                process->sender_program = completion->sender_program;
                result = posix_setup_queue(process);
                if (result == AETHER_OK) {
                    /* The answer is a request like every other one, so that
                     * there is one place that sends answers and one place that
                     * lets go of what they hold. */
                    struct posix_request *request =
                        posix_request_begin(process, completion, 0);
                    if (request == NULL)
                        result = AETHER_LIMIT;
                    else {
                        process->reply = reply;
                        process->request = request;
                        request->response.capability = process->channel;
                        request->response.rights = AMBUS_CHANNEL_RIGHTS;
                        posix_response(process, &control, AETHER_OK,
                                       completion->cookie);
                        posix_activate(process);
                        return;
                    }
                }
                posix_reap(process);
            }
        }
    }
    control = (struct aether_posix_control){.version = AETHER_POSIX_VERSION,
                                            .operation = AETHER_POSIX_CONNECT,
                                            .status = result};
    struct aether_message message = {.cookie = completion->cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    (void)aether_channel_send(reply, &message);
    (void)aether_destroy_handle(reply);
}

/* What a turn does with the request it has taken: run it from the top, and then
 * let go of it. */
struct posix_connection {
    struct aether_completion completion;
    aether_handle_t reply;
};

static void monitor_process(struct posix_process *process);
static void probe_process(struct posix_process *process);
static void service_main(void);

static void send_answer(struct posix_request *request) {
    struct posix_process *process = request->process;
    if (process->reply == 0) {
        posix_request_end(request);
        return;
    }
    posix_terminal_flush();
    int result = aether_channel_send(process->reply, &request->response);
    if (result == AETHER_BUSY)
        return;
    bool gone = result != AETHER_OK || process->disconnecting;
    posix_request_end(request);
    if (!gone)
        return;
    if (process->connected) {
        (void)posix_exit(process, 0);
        (void)posix_reap(process);
    } else {
        (void)aether_destroy_handle(process->reply);
        process->reply = 0;
    }
}

static void run_work(const struct posix_work *work) {
    if (work->kind == POSIX_WORK_SERVICES) {
        service_main();
        return;
    }
    if (work->kind == POSIX_WORK_DRIVERS) {
        posix_drivers_run();
        return;
    }
    if (work->kind == POSIX_WORK_CONNECT) {
        const struct posix_connection *connection = (void *)work->argument;
        accept_root(&connection->completion, connection->reply);
        return;
    }
    if (work->kind == POSIX_WORK_CONTROL) {
        posix_control_run(work->argument);
        return;
    }
    bool process_work = work->kind == POSIX_WORK_MONITOR ||
                        work->kind == POSIX_WORK_PROBE ||
                        work->kind == POSIX_WORK_SIGNAL;
    struct posix_request *request =
        process_work ? NULL : (void *)work->argument;
    struct posix_process *process =
        process_work ? (void *)work->argument : request->process;
    struct aether_completion completion =
        request != NULL ? request->completion : (struct aether_completion){0};
    aether_handle_t capability = request != NULL ? request->capability : 0;
    bool dispatching = true;
    switch (work->kind) {
    case POSIX_WORK_FILE:
        request->file_waiting = false;
        request->file_deferred = false;
        completion = request->file_completion;
        break;
    case POSIX_WORK_MESSAGE:
        posix_socket_connect_release(request);
        request->message_waiting = false;
        request->room_waiting = false;
        request->accept_waiting = false;
        completion = request->message_completion;
        request->message_completion = (struct aether_completion){0};
        break;
    case POSIX_WORK_MOUNT:
        request->mount_waiting = false;
        completion = request->mount_completion;
        request->mount_completion = (struct aether_completion){0};
        break;
    case POSIX_WORK_VT:
        request->vt_waiting = false;
        break;
    case POSIX_WORK_FRESH:
        break;
    case POSIX_WORK_ANSWER:
        send_answer(request);
        dispatching = false;
        break;
    case POSIX_WORK_MONITOR:
        monitor_process(process);
        dispatching = false;
        break;
    case POSIX_WORK_PROBE:
        probe_process(process);
        dispatching = false;
        break;
    case POSIX_WORK_SIGNAL:
        dispatching = false;
        break;
    case POSIX_WORK_CONTROL:
    case POSIX_WORK_CONNECT:
    case POSIX_WORK_SERVICES:
    case POSIX_WORK_DRIVERS:
        break;
    }
    if (dispatching)
        dispatch(request, &completion, capability);
    if (process->state == AETHER_POSIX_RUNNING &&
        (work->kind == POSIX_WORK_MONITOR || work->kind == POSIX_WORK_SIGNAL ||
         (process->signal_work & 1U) != 0 || process->signal_child_pending))
        (void)posix_signal_poll(process,
                                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC));
    if (!process_work && posix_work_current_slot() == process->slot) {
        const struct aether_queue_header *header =
            (void *)process->queue_mapping;
        uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                            POSIX_SERVICE_INTERVAL;
        while (process->state == AETHER_POSIX_RUNNING &&
               !posix_cloning(process) && !process->replacement.pending &&
               !process->exit_pending && !process->reap_pending &&
               process->request == NULL && !process_waiting(process) &&
               !process_answering(process)) {
            struct aether_queue_wait observed = {process->queue,
                                                 aether_queue_sequence(header)};
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                break;
            if (!aether_queue_pending(header)) {
                (void)aether_wait_queues(&observed, 1, deadline);
                if (!aether_queue_pending(header))
                    break;
            }
            struct aether_completion next = {0};
            struct posix_request *fresh =
                posix_request_begin(process, &next, 0);
            if (fresh == NULL)
                break;
            aether_handle_t memory = 0;
            if (aether_queue_receive(process->queue, header, &next, &memory) !=
                AETHER_OK) {
                posix_request_end(fresh);
                break;
            }
            fresh->queued = false;
            fresh->response.cookie = next.cookie;
            dispatch(fresh, &next, memory);
        }
    }
    posix_finish(process);
}

/* The operation a completion is asking for, read out of the control block it
 * carries. */
static uint32_t
completion_operation(const struct aether_completion *completion) {
    uint32_t operation = 0;
    if (completion->control_length >= 2 * sizeof(uint32_t))
        memcpy(&operation, completion->control + sizeof(uint32_t),
               sizeof(operation));
    return operation;
}

/* These requests touch only server state and never wait for another service. */
static bool immediate_request(const struct aether_completion *completion) {
    switch (completion_operation(completion)) {
    case AETHER_POSIX_GROUPS:
    case AETHER_POSIX_UID:
    case AETHER_POSIX_GID:
    case AETHER_POSIX_CAPABILITY:
    case AETHER_POSIX_PRCTL:
    case AETHER_POSIX_GETRLIMIT:
    case AETHER_POSIX_SETRLIMIT:
    case AETHER_POSIX_SCHEDULER:
    case AETHER_POSIX_FD_GET:
    case AETHER_POSIX_FD_SETFD:
    case AETHER_POSIX_FD_SETFL:
    case AETHER_POSIX_SETPGID:
    case AETHER_POSIX_GETPGID:
    case AETHER_POSIX_GETSID:
    case AETHER_POSIX_SETSID:
        return true;
    default:
        return false;
    }
}

static bool run_immediate(struct posix_request *request) {
    if (!take_request(request)) {
        request->queued = true;
        return false;
    }
    request->queued = false;
    const struct posix_work work = {.argument = (uintptr_t)request,
                                    .kind = POSIX_WORK_FRESH};
    run_work(&work);
    return true;
}

static void monitor_process(struct posix_process *process) {
    posix_exec_progress(process);
    posix_clone_progress(process);
    uint32_t ended = 0;
    if (ended_program(process, &ended))
        posix_exit(process, ended);
    if (process->state == AETHER_POSIX_ZOMBIE && process->ppid == 0 &&
        !process_answering(process)) {
        posix_reap(process);
        return;
    }
    /* A wait that is parked is asked again here, on the turn of the clock
     * rather than on anything the server was told: what it waits for is a
     * child changing state, and a child is another process that can change
     * state without this one hearing about it. */
    struct posix_request *parked =
        process->parked != 0 ? posix_request_scan(waiting_request, process)
                             : NULL;
    if (parked != NULL) {
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_WAIT};
        int result;
        bool ready = wait_child(process, parked->wait_pid, parked->wait_flags,
                                &control, &result);
        bool cancelled = process->wait_cancelled &&
                         process->cancel_cookie == parked->completion.cookie;
        if (ready || cancelled) {
            if (!ready)
                result = AETHER_INTERRUPTED;
            if (cancelled)
                process->wait_cancelled = false;
            posix_request_park(parked, false);
            posix_response(process, &control, result,
                           parked->completion.cookie);
        }
    }
}

static bool monitor_needs_worker(struct posix_process *process) {
    /* Sample the kernel's exit state without waking a worker for every live
     * process. The pool lock keeps the sampled thread handle alive. */
    ulock_lock(&posix_process_pool.lock);
    bool needs_worker = process_available(process) &&
                        (process->replacement.pending || process->cloning ||
                         process->parked != 0 || ended_program(process, NULL));
    ulock_unlock(&posix_process_pool.lock);
    return needs_worker;
}

static void probe_process(struct posix_process *process) {
    if (process->reply == 0 || process_answering(process))
        return;
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_PROBE};
    struct aether_message probe = {.control_length = sizeof(control)};
    memcpy(probe.control, &control, sizeof(control));
    if (aether_channel_send(process->reply, &probe) != AETHER_CLOSED)
        return;
    if (process->connected) {
        (void)posix_exit(process, 0);
        (void)posix_reap(process);
    } else {
        (void)aether_destroy_handle(process->reply);
        process->reply = 0;
    }
}

static bool post_process(struct posix_process *process, uint32_t kind) {
    ulock_lock(&posix_process_pool.lock);
    if (!process_available(process)) {
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    atomic_fetch_add_explicit(&process->working, 1, memory_order_relaxed);
    ulock_unlock(&posix_process_pool.lock);
    if (posix_work_try_post(process->slot, (uintptr_t)process, kind))
        return true;
    posix_finish(process);
    return false;
}

static bool post_control(struct posix_process *process, uintptr_t argument) {
    ulock_lock(&posix_process_pool.lock);
    if (!process_available(process)) {
        ulock_unlock(&posix_process_pool.lock);
        return false;
    }
    atomic_fetch_add_explicit(&process->working, 1, memory_order_relaxed);
    ulock_unlock(&posix_process_pool.lock);
    if (posix_work_try_post(process->slot, argument, POSIX_WORK_CONTROL))
        return true;
    posix_finish(process);
    return false;
}

/* Serve the clients the watcher says have something, without the full scan. */
static bool serve_ready(void) {
    bool work = false;
    for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
        if (!posix_ready_set(index))
            continue;
        struct posix_process *process = posix_processes[index];
        if (process == NULL || process->pid == 0) {
            (void)posix_ready_take(index);
            continue;
        }
        if (!process_available(process) ||
            process->state != AETHER_POSIX_RUNNING || posix_cloning(process) ||
            process->replacement.pending || process_answering(process) ||
            process_waiting(process)) {
            posix_ready_restore(index);
            continue;
        }
        if (!posix_ready_take(index))
            continue;
        for (;;) {
            struct posix_process *current = posix_processes[index];
            if (current == NULL || current->pid == 0)
                break;
            if (!process_available(current) ||
                current->state != AETHER_POSIX_RUNNING ||
                posix_cloning(current) || current->replacement.pending ||
                process_answering(current) || process_waiting(current)) {
                posix_ready_restore(index);
                break;
            }
            const struct aether_queue_header *mapping =
                (void *)current->queue_mapping;
            if (!aether_queue_pending(mapping))
                break;
            struct aether_completion completion = {0};
            struct posix_request *request =
                posix_request_begin(current, &completion, 0);
            if (request == NULL) {
                posix_ready_restore(index);
                break;
            }
            aether_handle_t capability;
            int fetched = aether_queue_receive(current->queue, mapping,
                                               &completion, &capability);
            if (fetched != AETHER_OK) {
                posix_request_end(request);
                if (aether_queue_pending(mapping))
                    posix_ready_restore(index);
                break;
            }
            request->completion = completion;
            request->capability = capability;
            request->response.cookie = completion.cookie;
            bool posted;
            if (immediate_request(&completion))
                posted = run_immediate(request);
            else if (posix_work_prepare(current->slot))
                posted = post_request(request, POSIX_WORK_FRESH);
            else
                posted = false;
            if (!posted) {
                posix_ready_restore(index);
                break;
            }
            work = true;
        }
    }
    return work;
}

static void service_main(void) {
    for (;;) {
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        (void)posix_fsclient_start(boot->endpoint);
        (void)posix_blockclient_start(boot->endpoint);
        (void)posix_drmclient_start(boot->endpoint);
        (void)posix_cdevclient_start(boot->endpoint, page_size);
        (void)posix_inputclient_start(boot->endpoint, page_size);
        (void)posix_soundclient_start(boot->endpoint, page_size);
        struct aether_queue_wait observed[POSIX_SERVICE_QUEUES];
        size_t count = 3;
        posix_pipe_observe(&observed[0]);
        posix_terminal_observe(&observed[1]);
        const struct aether_queue_header *header = (void *)service_mapping;
        observed[2] = (struct aether_queue_wait){service_queue,
                                                 aether_queue_sequence(header)};
        struct aether_completion notice;
        aether_handle_t received;
        while (aether_queue_receive(service_queue, header, &notice,
                                    &received) == AETHER_OK)
            if (received != 0)
                (void)aether_destroy_handle(received);
        atomic_store_explicit(&service_pending, false, memory_order_release);
        posix_pager_observe(&observed[count]);
        if (observed[count].queue != 0)
            ++count;
        if (posix_inet_watching()) {
            posix_inet_observe(&observed[count]);
            if (observed[count].queue != 0)
                ++count;
        }
        count += posix_fsclient_observe(&observed[count]);
        if (posix_blockclient_watching())
            posix_blockclient_observe(&observed[count++]);
        if (posix_drmclient_watching())
            posix_drmclient_observe(&observed[count++]);
        if (posix_cdevclient_watching())
            posix_cdevclient_observe(&observed[count++]);
        if (posix_usbclient_observe(&observed[count]))
            ++count;
        if (posix_inputclient_watching())
            posix_inputclient_observe(&observed[count++]);
        if (posix_soundclient_watching())
            posix_soundclient_observe(&observed[count++]);
        bool work = posix_pager_serve();
        posix_pager_collect(now);
        work = posix_pipe_poll(now) || work;
        work = posix_terminal_poll() || work;
        work = posix_inet_poll() || work;
        work = posix_fsclient_poll() || work;
        work = posix_blockclient_poll() || work;
        work = posix_drmclient_poll() || work;
        work = posix_cdevclient_poll() || work;
        work = posix_usbclient_poll(boot->endpoint, now) || work;
        work = posix_inputclient_poll() || work;
        work = posix_soundclient_poll(boot->endpoint, now) || work;
        work = posix_async_poll() || work;
        posix_terminal_flush();
        if (work) {
            posix_poke(POSIX_PROCESS_LIMIT);
            continue;
        }
        /* A queue whose sequence changed during the turn aborts the wait. */
        (void)aether_wait_queues(observed, count, now + POSIX_SERVICE_INTERVAL);
    }
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size != sizeof(*bootstrap) || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    boot = bootstrap;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return AETHER_INVALID;
    page_size = info.page_size;
    uint64_t size = (bootstrap->initramfs_size + page_size - 1U) &
                    ~((uint64_t)page_size - 1U);
    int64_t image =
        aether_map_any(0, bootstrap->initramfs, 0, size, AETHER_PROT_READ);
    if (image < 0)
        return (int)image;
    /* Kept, rather than left in a local, because the root switch is what
     * gives them up and it happens long after this function is done. */
    image_mapping = (uintptr_t)image;
    image_size = size;
    image_handle = bootstrap->initramfs;
    int result = aether_archive_open(&archive, (void *)(uintptr_t)image,
                                     bootstrap->initramfs_size);
    if (result != AETHER_OK)
        return result;
    posix_vfs_init(&archive, bootstrap->initramfs,
                   (const uint8_t *)(uintptr_t)image, (size_t)size);
    posix_drivers_init(bootstrap, &archive);
    result = posix_pager_init(page_size);
    if (result != AETHER_OK)
        return result;
    posix_execution_init(bootstrap, page_size);
    posix_files_init(&archive, bootstrap, page_size);
    posix_inet_init(bootstrap->endpoint, bootstrap->management, page_size);
    posix_pty_init();
    posix_memfd_init(page_size);
    posix_dmabuf_init(bootstrap->endpoint);
    posix_credential_init(page_size);
    result = posix_loader_init(page_size);
    if (result != AETHER_OK)
        return result;
    posix_nodes_init();
    if (bootstrap->devices)
        posix_pci_publish(bootstrap->devices);
    for (size_t index = 0;
         index < sizeof(boot_devices) / sizeof(boot_devices[0]); ++index) {
        result = posix_nodes_devtmpfs_publish(&boot_devices[index]);
        if (result != AETHER_OK)
            return result;
    }
    /* The three filesystems the server has before anything asks for one. */
    result = posix_nodes_devtmpfs(
        "/dev",
        &(struct posix_mount_origin){.source = "devtmpfs", .type = "devtmpfs"});
    if (result != AETHER_OK)
        return result;
    result = posix_nodes_mount(
        "/tmp",
        &(struct posix_mount_origin){.source = "tmpfs", .type = "tmpfs"}, 01777,
        (struct posix_owner){0, 0});
    if (result != AETHER_OK)
        return result;
    /* Mounted by the server rather than left for a program to ask for, because
     * the programs that read it are the ones that mount things: by the time
     * mount(8) runs it may already want to see what is mounted, and findmnt(1)
     * exists for nothing else. */
    result = posix_procfs_init(info.cpu_count);
    if (result != AETHER_OK)
        return result;
    result = posix_procfs_mount("/proc", &(struct posix_mount_origin){
                                             .source = "proc", .type = "proc"});
    if (result != AETHER_OK)
        return result;
    static const char *const descriptor_links[][2] = {
        {"/dev/fd", "/proc/self/fd"},
        {"/dev/stdin", "/proc/self/fd/0"},
        {"/dev/stdout", "/proc/self/fd/1"},
        {"/dev/stderr", "/proc/self/fd/2"},
    };
    for (size_t index = 0;
         index < sizeof(descriptor_links) / sizeof(descriptor_links[0]);
         ++index) {
        struct aether_archive_entry entry;
        result = posix_vfs_symlink(descriptor_links[index][0],
                                   descriptor_links[index][1],
                                   (struct posix_owner){0, 0}, &entry);
        if (result != AETHER_OK)
            return result;
    }
    /* And the machine's own description of itself, for the same reason and one
     * more: a program that reads /sys is asking what hardware there is before
     * it has anything to do with the hardware, which is exactly the question
     * this server is the only thing that can answer -- the card nodes are its,
     * published as the drivers register. */
    result = posix_sysfs_mount("/sys", &(struct posix_mount_origin){
                                           .source = "sysfs", .type = "sysfs"});
    if (result != AETHER_OK)
        return result;
    /* The cgroup hierarchy is made but not mounted. */
    result = posix_cgroupfs_init();
    if (result != AETHER_OK)
        return result;
    result = posix_pipe_init(page_size);
    if (result != AETHER_OK)
        return result;
    result = posix_control_init();
    if (result != AETHER_OK)
        return result;
    /* The route is mapped at the stride rather than at one page, because it is
     * a header and a row per process the pool can hold -- which is more than a
     * page of rows now that there can be many processes. */
    result = posix_terminal_init((uint32_t)POSIX_MAPPING_STRIDE,
                                 bootstrap->management);
    if (result != AETHER_OK)
        return result;
    int64_t handle = aether_queue_create(64);
    if (handle < 0)
        return (int)handle;
    endpoint_queue = (uint64_t)handle;
    int64_t endpoint = aether_queue_map(endpoint_queue, 0, 0);
    if (endpoint < 0)
        return (int)endpoint;
    endpoint_mapping = (uintptr_t)endpoint;
    handle = aether_queue_create(256);
    if (handle < 0)
        return (int)handle;
    posix_watcher = (uint64_t)handle;
    int64_t watched = aether_queue_map(posix_watcher, 0, 0);
    if (watched < 0)
        return (int)watched;
    watcher_mapping = (uintptr_t)watched;
    /* Where the words for the watches are, which the queue itself says: the
     * server knows the slots it watches under, not where the queue put them. */
    const struct aether_queue_header *ready_header =
        (const struct aether_queue_header *)watched;
    watcher_ready =
        (void *)((unsigned char *)watched + ready_header->watch_offset);
    watcher_ready_count = ready_header->watch_count;
    handle = aether_channel_create(endpoint_queue);
    if (handle < 0)
        return (int)handle;
    endpoint_channel = (uint64_t)handle;
    /* The queue the turns report on, which is this server's own and has no
     * other end: what is put on it is never read for anything, and the wake it
     * gives is the whole of what it is for. */
    handle = aether_queue_create(256);
    if (handle < 0)
        return (int)handle;
    poke_queue = (uint64_t)handle;
    int64_t poked = aether_queue_map(poke_queue, 0, 0);
    if (poked < 0)
        return (int)poked;
    poke_mapping = (uintptr_t)poked;
    handle = aether_channel_create(poke_queue);
    if (handle < 0)
        return (int)handle;
    poke_channel = (uint64_t)handle;
    handle = aether_queue_create(128);
    if (handle < 0)
        return (int)handle;
    service_queue = (uint64_t)handle;
    handle = aether_queue_map(service_queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    service_mapping = (uintptr_t)handle;
    handle = aether_channel_create(service_queue);
    if (handle < 0)
        return (int)handle;
    service_channel = (uint64_t)handle;
    uint64_t registration_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT;
    do {
        result =
            ambus_register(boot->endpoint, endpoint_channel, "system/posix", 1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
                 registration_deadline);
    if (result != AETHER_OK)
        return result;
    bool registered = false;
    uint64_t monitor_deadline = 0;
    struct {
        uint32_t pid;
        uint64_t monitor;
        uint64_t idle_monitor;
        uint64_t probe;
        uint64_t signal;
    } deadlines[POSIX_PROCESS_LIMIT] = {0};
    unsigned int hot_turns = 0;
    /* And the turns themselves, which are here rather than earlier because
     * everything they run against -- the filesystems, the clients, the watches,
     * the queue that reports back -- has to exist first. */
    posix_work_init(run_work, worker_done);
    if (!posix_work_prepare(POSIX_WORK_ACCEPT_SLOT) ||
        !posix_work_try_post(POSIX_WORK_SERVICE_SLOT, 0, POSIX_WORK_SERVICES))
        return AETHER_NO_MEMORY;
    if (!posix_work_try_post(POSIX_WORK_DRIVER_SLOT, 0, POSIX_WORK_DRIVERS))
        (void)aether_log_print(AETHER_LOG_WARN, "drivers: cannot start worker",
                               sizeof("drivers: cannot start worker") - 1);
    struct posix_connection connection;
    for (;;) {
        if (hot_turns < HOT_TURNS && serve_ready()) {
            ++hot_turns;
            continue;
        }
        hot_turns = 0;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        monitor_deadline = now + SIGNAL_INTERVAL;
        bool controls = posix_control_poll(post_control);
        for (size_t index = 0; index < posix_process_scan_limit(); ++index) {
            struct posix_process *process = posix_processes[index];
            if (process == NULL || !process->dispatchable ||
                process->pid == 0) {
                posix_work_retire(index);
                continue;
            }
            if (!process_available(process))
                continue;
            if (process->state != AETHER_POSIX_RUNNING) {
                posix_work_retire(index);
                continue;
            }
            if (deadlines[index].pid != process->pid) {
                deadlines[index].pid = process->pid;
                deadlines[index].monitor = 0;
                deadlines[index].idle_monitor = 0;
                deadlines[index].probe = 0;
                deadlines[index].signal = 0;
            }
            /* Exec, clone and wait all depend on a state change in another
             * thread. Check for progress promptly while a caller is parked. */
            if ((process->replacement.pending || process->cloning ||
                 process->parked != 0) &&
                deadlines[index].monitor > now + SIGNAL_INTERVAL)
                deadlines[index].monitor = now + SIGNAL_INTERVAL;
            if (now >= deadlines[index].monitor) {
                if (now >= deadlines[index].idle_monitor ||
                    monitor_needs_worker(process)) {
                    if (post_process(process, POSIX_WORK_MONITOR)) {
                        deadlines[index].monitor = now + MONITOR_INTERVAL;
                        /* Still reap idle signal sessions periodically. */
                        deadlines[index].idle_monitor =
                            now + IDLE_MONITOR_INTERVAL;
                    }
                    continue;
                }
                deadlines[index].monitor = now + MONITOR_INTERVAL;
            }
            if ((process->signal_work != 0 || process->signal_child_pending) &&
                now >= deadlines[index].signal) {
                if (post_process(process, POSIX_WORK_SIGNAL))
                    deadlines[index].signal = now + SIGNAL_INTERVAL;
            } else if (now >= deadlines[index].probe) {
                if (post_process(process, POSIX_WORK_PROBE))
                    deadlines[index].probe = now + RESPONSE_TIMEOUT;
            }
        }
        struct aether_queue_wait observed[4];
        size_t count = 1;
        const struct aether_queue_header *mapping = (void *)endpoint_mapping;
        observed[0] = (struct aether_queue_wait){
            endpoint_queue, aether_queue_sequence(mapping)};
        /* The programs' queues are not named here. */
        const struct aether_queue_header *watcher_header =
            (void *)watcher_mapping;
        observed[count++] = (struct aether_queue_wait){
            posix_watcher, aether_queue_sequence(watcher_header)};
        /* And the queue the turns report on, which is the other thing that
         * happens while the loop is not looking. */
        const struct aether_queue_header *poke_header =
            (const struct aether_queue_header *)poke_mapping;
        observed[count++] = (struct aether_queue_wait){
            poke_queue, aether_queue_sequence(poke_header)};
        posix_control_observe(&observed[count++]);
        /* The notices are taken off the queues without being read for anything:
         * what one says is that some program has something to be served, or
         * that a turn has finished with something, and the passes below ask
         * those questions themselves. */
        struct aether_completion notice;
        aether_handle_t notice_handle = 0;
        while (aether_queue_receive(posix_watcher, (void *)watcher_mapping,
                                    &notice, &notice_handle) == AETHER_OK) {
            if (notice_handle != 0)
                (void)aether_destroy_handle(notice_handle);
            notice_handle = 0;
        }
        while (aether_queue_receive(poke_queue, (void *)poke_mapping, &notice,
                                    &notice_handle) == AETHER_OK) {
            if (notice_handle != 0)
                (void)aether_destroy_handle(notice_handle);
            notice_handle = 0;
        }
        atomic_store_explicit(&poke_pending, false, memory_order_release);
        /* Recheck readiness after disarming the coalesced completion notice. */
        bool work = serve_ready() || controls;
        /* What is parked is a record in the pool now and not a state of a
         * process, so each of these three walks is over the requests rather
         * than over the processes: a process can have several of them waiting
         * at once, each on a different thing, and each is run again when its
         * own thing has happened. */
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(deferred_file_request, NULL);
            if (ready == NULL)
                break;
            /* What the request parked on is cleared by the turn that runs it,
             * not here -- see `run_work` -- because a walk that took it off the
             * list and then found no room to run it would have cleared the very
             * flag that says it is still waiting. */
            if (!post_request(ready, POSIX_WORK_FILE))
                break;
            work = true;
        }
        /* A receive that is waiting for a message runs again once there is one.
         */
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(waiting_message_request, NULL);
            if (ready == NULL)
                break;
            if (!post_request(ready, POSIX_WORK_MESSAGE))
                break;
            work = true;
        }
        /* A send that is waiting for room in a ring runs again once there is
         * some, which is once whoever is reading the other end has taken
         * something out of it. */
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(waiting_room_request, NULL);
            if (ready == NULL)
                break;
            if (!post_request(ready, POSIX_WORK_MESSAGE))
                break;
            work = true;
        }
        /* And an accept that is waiting for a connection runs again once one
         * has arrived, which is the third wait of the same shape: a program
         * connecting to a name is what ends it. */
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(waiting_accept_request, NULL);
            if (ready == NULL)
                break;
            if (!post_request(ready, POSIX_WORK_MESSAGE))
                break;
            work = true;
        }
        /* A mount that is waiting runs again once what it is waiting for is
         * over. */
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(waiting_mount_request, NULL);
            if (ready == NULL)
                break;
            if (!post_request(ready, POSIX_WORK_MOUNT))
                break;
            work = true;
        }
        /* A virtual terminal that is being waited for runs again once it is the
         * one being looked at, which is a question with an answer in this
         * server rather than anywhere else: a switch is made by another
         * request, and the request that asked to wait for it is only ever run
         * again from here. */
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(waiting_vt_request, NULL);
            if (ready == NULL)
                break;
            if (!post_request(ready, POSIX_WORK_VT))
                break;
            work = true;
        }
        bool congested = false;
        struct aether_completion completion;
        aether_handle_t capability;
        if (posix_work_prepare(POSIX_PROCESS_LIMIT) &&
            aether_queue_receive(endpoint_queue, mapping, &completion,
                                 &capability) == AETHER_OK) {
            work = true;
            struct ambus_control control;
            if (capability == 0 &&
                ambus_decode(&completion, &control) == AETHER_OK) {
                if (!registered && control.operation == AMBUS_REGISTER &&
                    completion.cookie == 1) {
                    if (control.status != AETHER_OK)
                        return control.status;
                    registered = true;
                }
            } else {
                connection = (struct posix_connection){completion, capability};
                (void)posix_work_try_post(POSIX_PROCESS_LIMIT,
                                          (uintptr_t)&connection,
                                          POSIX_WORK_CONNECT);
            }
        }
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(fresh_request_ready, NULL);
            if (ready == NULL || !post_request(ready, POSIX_WORK_FRESH))
                break;
            work = true;
        }
        for (;;) {
            struct posix_request *ready =
                posix_request_scan(answering_request_ready, NULL);
            if (ready == NULL)
                break;
            if (!post_request(ready, POSIX_WORK_ANSWER)) {
                congested = true;
                break;
            }
            work = true;
        }
        /* Queue and worker notifications wake an idle dispatcher. */
        if (!work) {
            uint64_t deadline =
                congested && now + UINT64_C(1000000) < monitor_deadline
                    ? now + UINT64_C(1000000)
                    : monitor_deadline;
            (void)aether_wait_queues(observed, count, deadline);
        }
    }
}
