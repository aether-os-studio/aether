#ifndef POSIX_STATE_H
#define POSIX_STATE_H

#include <aether/posix.h>
#include <aether/archive.h>
#include <aether/signal.h>
#include <stdbool.h>
#include "layout.h"
#include "sessions.h"
#include "socket.h"

struct posix_filesystem;

/* How many processes there may be at once, which is also the width of the
 * terminal route's per-process rows -- see `terminal_events.c`. */
#define POSIX_PROCESS_LIMIT 512U

/* How long the name a process goes by may be, terminator included. */
#define POSIX_COMM_LENGTH 16U

struct posix_process;
struct signal_session;
struct posix_description;
struct posix_pipe_end;
struct posix_pty;
struct posix_terminal;
struct posix_pidfd_watch;

struct posix_descriptor {
    struct posix_description *description;
    struct posix_descriptor *next;
    struct posix_descriptor *previous;
    struct posix_process *process;
    struct posix_poll_target *poll;
    uint32_t number;
    uint32_t flags;
};

/* Reopening a memfd creates an independent open description, while its size,
 * seals and backing memory still belong to the same anonymous file. */
struct posix_memfd {
    _Atomic uint32_t references;
    aether_handle_t memory;
    struct posix_dmabuf *lease;
    uint64_t capacity;
    uint64_t length;
    uint32_t seals;
    bool fs_context;
};

/* What a description stands for: the one kind of thing it is, which is what
 * says which of its fields are the ones it uses. */
enum posix_description_kind {
    /* Bytes in a filesystem, or in the image the machine booted from. */
    POSIX_DESCRIPTION_FILE,
    /* A device the server reaches over a channel of its own. */
    POSIX_DESCRIPTION_DEVICE,
    POSIX_DESCRIPTION_PIPE,
    POSIX_DESCRIPTION_SOCKET,
    /* An end of a pseudoterminal, which is a device and a terminal at once. */
    POSIX_DESCRIPTION_PTY,
    /* The terminal a driver publishes, which is a device with a screen rather
     * than a pair with an end. */
    POSIX_DESCRIPTION_TERMINAL,
    POSIX_DESCRIPTION_MEMFD,
    POSIX_DESCRIPTION_PIDFD,
    POSIX_DESCRIPTION_SYNC,
    POSIX_DESCRIPTION_EVENTFD,
};

struct posix_description {
    /* The pool this description lives in links it through here, which is why it
     * comes first: see `sessions.h`. */
    struct session_link link;
    uint64_t identifier;
    _Atomic uint64_t offset;
    uint64_t inode;
    aether_handle_t channel;
    aether_handle_t cdev;
    _Atomic uint32_t status;
    struct posix_description *async_next;
    int32_t async_owner;
    uint32_t async_uid, async_euid, async_events;
    uint64_t async_read_stamp, async_write_stamp;
    struct posix_descriptor *aliases;
    /* Descriptors, queued messages and pager entries holding this file. */
    _Atomic uint32_t references;
    bool file;
    /* The path the file was opened by, or null for a descriptor that was not
     * opened by one -- a pipe, a socket, a device named by its number. */
    char *path;
    struct aether_archive_entry entry;
    /* The filesystem the bytes of the file are in, for a file that has them: it
     * is resolved once, when the file is opened, and held from then on. */
    const struct posix_filesystem *filesystem;
    void *filesystem_context;
    void *filesystem_hold;
    struct posix_file_watch *file_watch;
    /* Held while this description has its bytes in the initramfs image: the
     * image is given up when the root moves, and a file still being read out of
     * it is why that has to wait. */
    bool initramfs;
    /* Which of the kinds above this is, and so which of the fields below are
     * the ones it uses. */
    uint32_t kind;
    /* An end of a ring of messages. A pair of sockets has one as well, which is
     * why this is not one of the fields that share their room. */
    struct posix_pipe_end *pipe;
    /* Everything a socket is apart from the descriptor that names it: made for
     * the descriptions that are sockets, and null for every other kind. */
    struct posix_socket *socket;
    struct posix_pidfd_watch *pidfd_watch;
    /* What one kind alone uses. A description is one of these, never two, so
     * they share their room rather than each taking some of it. */
    union {
        struct {
            aether_handle_t sync_memory;
            uint32_t sync_minor;
        };
        struct {
            aether_handle_t eventfd_memory;
            bool eventfd_semaphore;
        };
        struct {
            /* The pair an end of a pseudoterminal belongs to, and the terminal
             * the server draws that end as. */
            struct posix_pty *pty;
            struct posix_terminal *terminal;
        };
        /* What `memfd_create` makes, and what a program maps so that another
         * program mapping it too is mapping the same memory. */
        struct posix_memfd *memfd;
        /* The binding named by an O_PATH descriptor for a Unix socket. */
        struct unix_listener *socket_path;
        /* The process a pidfd open made the descriptor watch. */
        uint32_t pidfd;
    };
    /* Where this descriptor is in an event device's stream, which is the one
     * kind of device whose read is a stream rather than a place in a file. */
    uint64_t input_position;
    _Atomic bool input_revoked;
};

int posix_install_character(struct posix_process *process,
                            const struct aether_archive_entry *entry,
                            aether_handle_t channel, uint32_t status,
                            uint32_t flags);
int posix_fd_cdev(struct posix_process *process, uint64_t descriptor,
                  uint64_t object, aether_handle_t capability);
/* A socket that is not connected to anything yet, which is what a program that
 * makes one of its own is given: a descriptor with a socket on it and no
 * stream, which every call that moves bytes refuses as not connected. */
int posix_install_socket(struct posix_process *process, uint64_t inode,
                         uint32_t status, uint32_t flags,
                         const struct posix_socket *shape);
/* Connect a descriptor that is already a socket to an end: the socket has been
 * there all along, and this is the moment it becomes a conversation. */
int posix_connect_description(struct posix_process *process,
                              uint32_t descriptor, struct posix_pipe_end *end,
                              struct posix_peer_credentials peer);
/* `mode` is the file mode the descriptor reports, which is what a program tells
 * a pipe from a socket by -- they are served identically here, and the only
 * thing that differs is what a caller is told it is holding, and what the
 * descriptor answers when it is asked a socket's question. */
int posix_install_pipe(struct posix_process *process,
                       struct posix_pipe_end *end, uint64_t inode,
                       uint32_t mode, uint32_t status, uint32_t flags,
                       const struct posix_socket *shape);
int posix_reopen_pipe(struct posix_process *process,
                      const struct posix_description *source, uint32_t status,
                      uint32_t flags);
/* A descriptor that stands for a memory object rather than for a file. */
int posix_install_memfd(struct posix_process *process, aether_handle_t memory,
                        uint64_t capacity, uint64_t length, uint32_t status,
                        uint32_t flags, struct posix_dmabuf *lease);
int posix_reopen_memfd(struct posix_process *process,
                       const struct posix_description *source, uint32_t status,
                       uint32_t flags);
/* A descriptor that stands for a process rather than for a file: what a
 * program holds in a wait set so that it wakes when that process ends. */
int posix_install_pidfd(struct posix_process *process, uint32_t pid,
                        uint32_t status, uint32_t flags);
int posix_pidfd_poll_state(struct posix_process *,
                           struct aether_posix_control *, uint32_t);
int posix_install_sync(struct posix_process *process, aether_handle_t memory,
                       uint32_t minor, uint32_t flags);
int posix_eventfd_create(struct posix_process *, struct aether_posix_control *,
                         uint32_t page);
int posix_eventfd_memory(struct posix_process *, struct aether_posix_control *,
                         uint32_t page);

/* The device number a pidfd reports. */
#define POSIX_DEVICE_PIDFD AETHER_DEVICE(AETHER_MAJOR_MEMORY, 12)

/* What a file asks a process to become, when the process runs it. */
struct posix_setid {
    uint32_t uid;
    uint32_t gid;
    bool user;
    bool group;
};

/* The six numbers an identity is, kept somewhere they can be put back from. */
struct posix_capabilities {
    uint64_t effective;
    uint64_t permitted;
    uint64_t inheritable;
    uint64_t bounding;
    uint64_t ambient;
    uint32_t securebits;
    bool no_new_privs;
};

struct posix_identity {
    uint32_t uid;
    uint32_t gid;
    uint32_t euid;
    uint32_t egid;
    uint32_t suid;
    uint32_t sgid;
    struct posix_capabilities capabilities;
};

struct posix_execution {
    aether_handle_t thread;
    aether_handle_t queue;
    aether_handle_t channel;
    uintptr_t mapping;
    uint64_t cookie;
    /* When this replacement stops being waited for. */
    uint64_t deadline;
    /* What the file being run asks of the identity, read where the file was
     * resolved and applied where the program is installed. */
    struct posix_setid setid;
    char executable[AETHER_POSIX_PATH_MAX];
    bool pending;
};

/* One request a process has made and this server has taken. */
struct posix_request {
    /* The pool links through here, so it comes first -- see `sessions.h`. */
    struct session_link link;
    /* The process this request belongs to, which is what the walks below are
     * looking at when they pick the requests out of the pool. */
    struct posix_process *process;
    /* The request as it arrived: the completion it came in on, which is what
     * running it again from the top is given, and the handle it carried, which
     * this request owns until it is answered. */
    struct aether_completion completion;
    aether_handle_t capability;
    uint64_t identifier;
    bool queued;
    /* The answer, once there is one, and whether there is one to send. */
    struct aether_message response;
    aether_handle_t response_owned;
    /* Atomic, and exchanged rather than read and written, because more than one
     * thread can be answering the same request at the same instant -- the
     * serving loop's turn of the clock and the turn that runs a cancellation
     * are two of them -- and a plain read-then-write lets both of them believe
     * they were the one that answered. */
    _Atomic bool responding;
    /* Waiting for a child to change state -- the `WAIT` request. */
    _Atomic bool waiting;
    int64_t wait_pid;
    uint32_t wait_flags;
    /* Waiting for the filesystem, or deferred behind another request that has
     * the filesystem client. */
    bool file_waiting;
    bool file_deferred;
    /* And what the wait is for, when it is the terminal pair: a read of one is
     * the only request that a pair being read from holds up. */
    bool file_terminal;
    /* And what the pair's generation was when this request tried to read it. */
    uint64_t file_terminal_generation;
    /* And the same fact for the event devices: the device this request is a
     * read of, or zero when it is not a read of one. */
    uint64_t file_device;
    /* And whether the request reaches the filesystem, which decides whether it
     * is frozen while no one serves the filesystem or run again regardless. */
    bool file_filesystem;
    uint64_t file_order;
    struct aether_completion file_completion;
    /* Waiting for a mount: for the service that serves a filesystem, or for a
     * call it has out to one. `mount_service` is which of the two. */
    bool mount_waiting;
    bool mount_service;
    struct aether_completion mount_completion;
    /* Waiting for a virtual terminal to become the one being looked at -- the
     * `VT` request. */
    bool vt_waiting;
    uint32_t vt_wait_number;
    /* Waiting for a message that has not been sent yet, or for room in a ring
     * to send one into. */
    bool message_waiting;
    bool room_waiting;
    struct unix_listener *connect_listener;
    /* The bound node required by a pathname connect, if any. */
    uint64_t connect_node;
    /* Waiting for a connection to arrive on a listener, which is the same kind
     * of wait again: a request parked on its own completion, run again from the
     * top when the thing it waits for has happened. */
    bool accept_waiting;
    struct aether_completion message_completion;
    /* A window onto the client's memory that a data request left mapped because
     * the answer it is waiting for will be written into it. */
    uint64_t file_window;
    uint64_t file_window_size;
    aether_handle_t sendfile_memory;
};

struct posix_timer {
    uint64_t interval_ns;
    uint64_t deadline_ns;
};

/* How many timers one program may have made at once. */
#define POSIX_NAMED_TIMER_LIMIT 8U

/* A timer a program made for itself, which is the other kind from the three
 * `posix_timer`s above: a program asks for one by name, several can be
 * outstanding, and it chooses the signal each one sends. */
struct posix_timer_named {
    uint64_t interval_ns;
    uint64_t deadline_ns;
    uint32_t signal;
    uint32_t overrun;
    bool live;
};

struct posix_fs_context {
    _Atomic uint32_t references;
    _Atomic uint32_t umask;
    char cwd[AETHER_POSIX_PATH_MAX];
    char root[AETHER_POSIX_PATH_MAX];
};

struct posix_process {
    /* The pool a process lives in links it through here, which is why it comes
     * first: a link is a process, so the pointer the pool hands back is used as
     * one without an adjustment, and the table of links is a table of
     * processes. */
    struct session_link link;
    uint32_t pid;
    uint32_t ppid;
    uint32_t parent_pgid;
    uint32_t parent_sid;
    uint32_t pgid;
    uint32_t sid;
    uint32_t state;
    uint64_t start_ticks;
    _Atomic size_t cgroup;
    /* Who this process is. */
    uint32_t uid;
    uint32_t gid;
    uint32_t euid;
    uint32_t egid;
    uint32_t suid;
    uint32_t sgid;
    uint32_t groups[AETHER_POSIX_GROUPS_LIMIT];
    uint32_t group_count;
    int32_t dumpable;
    struct posix_capabilities capabilities;
    struct ulock capability_lock;
    uint32_t wait_status;
    uint32_t slot;
    /* Counters and not fields: the turns that move them are the ones running
     * this process's requests, and they are not the turn that reads them -- the
     * serving loop asks both of every process on every turn, to decide whether
     * to take another request from it. */
    _Atomic uint32_t parked;
    _Atomic uint32_t answering;
    /* How many of this process's requests a turn is working on right now. */
    _Atomic uint32_t working;
    _Atomic bool dispatchable;
    _Atomic bool tearing_down;
    /* A teardown that was asked for while one of those was in a turn: what it
     * was and what to do about it. See `posix_reap`. */
    _Atomic bool reap_pending;
    _Atomic bool exit_pending;
    uint32_t exit_status;
    _Atomic uint64_t sender_program;
    _Atomic bool execed;
    /* Whether this process is one the server started, as opposed to one that
     * connected to it. */
    bool connected;
    _Atomic(struct posix_terminal *) terminal;
    /* The same thing for a pseudoterminal, and a second field rather than one
     * that can hold either because the two are different objects answering
     * different requests: a `posix_terminal` is a route to a driver, and a
     * `posix_pty` is a pair this server holds. */
    struct posix_pty *pty;
    struct signal_session *signal_sessions;
    struct ulock signal_lock;
    _Atomic uint32_t signal_work;
    _Atomic bool signal_child_pending;
    _Atomic uint64_t signal_child_handler;
    _Atomic uint64_t signal_child_flags;
    struct aether_signal_action actions[AETHER_SIGNAL_LIMIT];
    uint64_t signal_pending;
    /* Who asked for each signal that is waiting, one entry per number, beside
     * the bit that says it is waiting. */
    uint32_t signal_sender[AETHER_SIGNAL_LIMIT];
    uint8_t signal_origin[AETHER_SIGNAL_LIMIT];
    uint64_t signal_initial_mask;
    /* The signal this process asked to be given when the process that made it
     * ends, and zero for one that asked for nothing. */
    uint32_t death_signal;
    uint32_t signal_exit;
    uint32_t stop_signal;
    uint32_t stop_event;
    bool stopped;
    bool continued_event;
    uint64_t stopped_at;
    aether_handle_t view_memory;
    aether_handle_t thread;
    aether_handle_t queue;
    aether_handle_t channel;
    aether_handle_t reply;
    aether_handle_t control_channel;
    uint64_t control_tag;
    _Atomic uint64_t cancel_cookie;
    _Atomic bool wait_cancelled;
    struct ulock view_lock;
    struct aether_posix_view *view;
    uintptr_t queue_mapping;
    size_t view_size;
    bool disconnecting;
    /* The request being dispatched, while one is, and null the rest of the
     * time. */
    struct posix_request *request;
    /* What belongs to the process rather than to one of its requests: the
     * program it is being replaced with, the child it is cloning itself into,
     * and the cancellation a signal asked for. */
    struct posix_execution replacement;
    _Atomic bool cloning;
    _Atomic bool clone_ready;
    uint64_t clone_entry;
    uint64_t clone_stack;
    uint64_t clone_cookie;
    uint64_t clone_deadline;
    uint32_t clone_operation;
    struct aether_posix_clone_args clone_args;
    uint32_t clone_child;
    uint32_t clone_origin;
    int clone_pidfd;
    int clone_error;
    struct posix_timer timers[3];
    /* And the ones a program made for itself, which are not inherited: a
     * program that forks gets a child with none of them, because a timer counts
     * down to tell *a* program something and the child is not the one that
     * asked. */
    struct posix_timer_named named_timers[POSIX_NAMED_TIMER_LIMIT];
    struct posix_fs_context *fs;
    char *cwd;
    /* The top of the filesystem as this process sees it, which is what `chroot`
     * sets and what every path it gives is resolved below. */
    char *root;
    /* What this process may use, a pair per resource -- see `limits.c`, which
     * is where the pair is set, inherited and answered. */
    uint64_t rlimit_soft[AETHER_POSIX_RLIMIT_COUNT];
    uint64_t rlimit_hard[AETHER_POSIX_RLIMIT_COUNT];
    /* What this process asked to be scored as when the machine runs out of
     * memory, which is what /proc/<pid>/oom_score_adj reads and writes -- see
     * `procfs.c`. */
    _Atomic int oom_score_adjust;
    int oom_score_adjust_min;
    /* What this process is called, which is the last part of the path the
     * program it is running was started from -- the same answer Linux gives,
     * and for the same reason: the name belongs to the program rather than
     * being one the process chose. */
    char comm[POSIX_COMM_LENGTH];
    char executable[AETHER_POSIX_PATH_MAX];
    struct posix_poll_watch *poll_watches;
    struct posix_descriptor descriptors[AETHER_POSIX_FD_LIMIT];
};

/* The two flags a request carries that the serving loop asks about, each kept
 * in step with a count on the process that owns the request. */
static inline void posix_request_park(struct posix_request *request, bool on) {
    if (atomic_exchange_explicit(&request->waiting, on, memory_order_acq_rel) ==
        on)
        return;
    if (on)
        atomic_fetch_add_explicit(&request->process->parked, 1,
                                  memory_order_relaxed);
    else
        atomic_fetch_sub_explicit(&request->process->parked, 1,
                                  memory_order_relaxed);
}

static inline void posix_request_respond(struct posix_request *request,
                                         bool on) {
    if (atomic_exchange_explicit(&request->responding, on,
                                 memory_order_acq_rel) == on)
        return;
    if (on)
        atomic_fetch_add_explicit(&request->process->answering, 1,
                                  memory_order_relaxed);
    else
        atomic_fetch_sub_explicit(&request->process->answering, 1,
                                  memory_order_relaxed);
}

/* The processes that exist, in a pool rather than a table of fixed length. */
extern struct session_pool posix_process_pool;
/* The pool's table is a table of links and a link is the first thing in a
 * process, so the cast is exact: the pointer at an index is the process that
 * lives there, or NULL when the pool has not reached that far. */
#define posix_processes                                                        \
    ((struct posix_process **)(void *)posix_process_pool.table)
/* How far the table reaches: an index that is past this is one the pool has
 * never grown to, and reading the table there is reading past it. */
#define posix_process_capacity (posix_process_pool.table_capacity)
#define posix_process_scan_limit()                                             \
    (atomic_load_explicit(&posix_process_pool.next_id, memory_order_acquire))
/* The queue the server is told on when a program's queue has something in it.
 */
extern aether_handle_t posix_watcher;

/* The requests that are in flight, in a pool rather than on their processes --
 * see the note on `struct posix_request`. */
extern struct session_pool posix_request_pool;
#define posix_requests                                                         \
    ((struct posix_request **)(void *)posix_request_pool.table)
#define posix_request_capacity (posix_request_pool.table_capacity)

/* Take a request record for a completion that has just arrived, or NULL when
 * the pool has run out of room. */
struct posix_request *
posix_request_begin(struct posix_process *process,
                    const struct aether_completion *completion,
                    aether_handle_t capability);
/* Give up a request record and whatever it still owns. */
void posix_request_end(struct posix_request *request);
/* The request a cookie names among a process's, or NULL when it names none. */
struct posix_request *posix_request_find(struct posix_process *process,
                                         uint64_t cookie);
/* The first request in flight the predicate accepts, or NULL when none does. */
struct posix_request *posix_request_scan(
    bool (*accept)(const struct posix_request *request, const void *context),
    const void *context);
/* Let go of every request a process has in flight, whether or not it was
 * answered. */
void posix_request_abandon(struct posix_process *process);

void posix_response(struct posix_process *process,
                    struct aether_posix_control *control, int result,
                    uint64_t cookie);
void posix_cancel_wait(struct posix_process *process, uint64_t cookie);

/* The identity the machine's init is given, held back from the sequence in
 * state.c so that no ordinary program can be handed it first. */
#define POSIX_INIT_PID 1U

/* `pid` is the identity to give the new process, or zero to take the next one
 * in sequence -- which is what every caller but the boot's init wants. */
struct posix_process *posix_create(struct posix_process *parent, uint32_t pid,
                                   int *error);
void posix_activate(struct posix_process *process);
/* Give a process the final component of its executable's path as its name. */
void posix_name_process(struct posix_process *process, const char *path);
struct posix_process *posix_find(uint32_t pid);
bool posix_sender_matches(struct posix_process *process, uint64_t identifier);
struct posix_process *posix_find_sender(uint64_t identifier);
void posix_publish(struct posix_process *process);
uint32_t posix_umask(const struct posix_process *process);
uint32_t posix_set_umask(struct posix_process *process, uint32_t mask);
void posix_fs_share(struct posix_process *process,
                    struct posix_process *parent);
void posix_fs_release(struct posix_process *process);
/* A mount has moved from one name to another, so every name a process has
 * written down below the first is written down again below the second -- see
 * the note where it is defined, which is where the reason it is needed is. */
void posix_repath_processes(const char *from, const char *to);
void posix_close_exec(struct posix_process *process);
void posix_finish(struct posix_process *process);
/* Take a process apart, and say whether the record went with it. */
bool posix_reap(struct posix_process *process);
bool posix_exit(struct posix_process *process, uint32_t status);
int posix_install(struct posix_process *process, uint32_t minimum,
                  aether_handle_t channel, uint64_t inode, uint32_t status,
                  uint32_t flags);
/* A file, named by the path it was reached by when it has one. */
int posix_install_file(struct posix_process *process,
                       const struct aether_archive_entry *entry,
                       uint32_t status, uint32_t flags, const char *path);
/* Hold the memory the initramfs is mapped in for as long as something reads out
 * of it, and let it go again. */
void posix_initramfs_hold(void);
void posix_initramfs_drop(void);
int posix_install_device(struct posix_process *process,
                         const struct aether_archive_entry *entry,
                         uint32_t status, uint32_t flags);
void posix_advance(struct posix_description *description, uint64_t offset);
/* Hold a description for something other than a descriptor -- a message that
 * has been sent and not yet received -- and let it go again. */
void posix_description_hold(struct posix_description *description);
void posix_description_put(struct posix_description *description);
/* A descriptor for a description that already exists -- what a received
 * descriptor is -- and how many more a process could be given. */
int posix_attach_description(struct posix_process *process, uint32_t minimum,
                             struct posix_description *description,
                             uint32_t flags);
unsigned int posix_descriptor_room(const struct posix_process *process);
int posix_read_file(struct posix_process *process, uint32_t descriptor,
                    uint64_t expected, uint64_t requested, uint64_t *offset,
                    uint64_t *count);
int posix_close_fd(struct posix_process *process, uint32_t descriptor);
int posix_duplicate_fd(struct posix_process *process, uint32_t source,
                       uint32_t target, bool exact, uint32_t flags);
int posix_set_fd_flags(struct posix_process *process, uint32_t descriptor,
                       uint32_t flags);
void posix_description_publish(struct posix_description *description);
struct posix_poll_state *
posix_description_poll_source(const struct posix_description *description);
void posix_file_watch_acknowledge(struct posix_file_watch *watch);
int posix_file_poll_consume(struct posix_process *process,
                            struct aether_posix_control *control);
int posix_async_owner(struct posix_process *process,
                      struct posix_description *description, bool setting,
                      int32_t *owner);
bool posix_async_poll(void);
int posix_set_status(struct posix_process *process, uint32_t descriptor,
                     uint32_t status);
int64_t posix_seek(struct posix_process *process, uint32_t descriptor,
                   int64_t offset, uint32_t whence);
int posix_setpgid(struct posix_process *process, uint32_t pid, uint32_t group);
int64_t posix_setsid(struct posix_process *process);

#endif
