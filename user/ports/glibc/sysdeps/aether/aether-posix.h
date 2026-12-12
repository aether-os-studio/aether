/* The connection to the posix server, and the requests that go down it.

   Every POSIX entry point in this directory is one of these: a control block
   with an operation and six argument slots (see <aether/posix.h>), the
   connection to the server that answers it, and a wait for the answer. The
   parts that are the same every time are here so that an entry point is about
   what it asks rather than about how it is asked.

   Three things are worth knowing before reading one.

   The connection is opened on first use and not at startup. It is a set of
   handles -- a queue, a channel, a mapping of the server's own view of this
   process -- and opening it is a conversation with the server, which a program
   that never calls into the C library should not pay for. What makes it
   possible to open it late is the auxv: `getauxval (AETHER_AT_BOOTSTRAP)` is
   the `struct aether_bootstrap` every program is started with, which is what
   names the server.

   A request is a *region* when it needs one. Some requests carry nothing but
   the control block -- a mode, a length, a descriptor -- and some carry a path
   or a buffer. Those get a memory object of their own, mapped read-only from
   the server's side, which is the only way to hand it anything.

   The answer comes back on a queue that every thread of the program shares,
   and it is matched to the call by the cookie the request was sent with. So
   one thread reads the queue for all of them, and any thread may: a message is
   taken exactly once whatever the turns are doing, which is what lets a
   handler read the answer to a request it made of its own while the frame it
   interrupted was reading. See `serve` and `aether_queue_receive`. */

#ifndef _AETHER_POSIX_CLIENT_H
#define _AETHER_POSIX_CLIENT_H 1

#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#include <aether/ipc.h>
#include <aether/posix.h>
#include <aether/types.h>

struct clone_args;

/* What an entry point answers once a request has come back. The requests below
   report an errno code rather than setting `errno`, because a helper that set
   it would also have to know whether its caller wanted -1 or a null pointer.
   This is the one place that choice is made, and it is made the same way every
   time: the call's own answer -- a count, an address, a zero -- or -1 with the
   reason in `errno`. */
static inline int __aether_finish(int error) {
    if (error == 0)
        return 0;
    __set_errno(error);
    return -1;
}

/* Open the connection if it is not open yet, and say what went wrong if it
   cannot be opened at all. Zero on success. */
int __aether_connect(void) attribute_hidden;

/* The same request as above with the room as the whole region rather than
   behind a path. `getcwd` and the path of a descriptor ask this way: there is
   no name to send, and the answer is what the server writes. */
int __aether_room_request(struct aether_posix_control *control, void *room,
                          size_t room_size, size_t *used) attribute_hidden;

/* One request, waited for. `memory` is the region the operation reads (or
   writes into), or zero; `details` receives the completion, which is how a
   reply reports a handle it sent; `file` receives the handle itself. The
   control block is the caller's and is written with the reply. Zero on
   success, or an errno code -- including the server's own, mapped through
   `__aether_errno`. */
int __aether_posix_request(struct aether_posix_control *control,
                           aether_handle_t memory, uint64_t length,
                           struct aether_completion *details,
                           aether_handle_t *file) attribute_hidden;

/* The two shapes of request that carry a path. The plain one sends the path
   and nothing else; the `room` one lays the caller's buffer after the path in
   the same region, which is what readlink and getcwd need and what a request
   with one region can do. */
int __aether_path_request(struct aether_posix_control *control,
                          const char *path, struct aether_completion *details,
                          aether_handle_t *file) attribute_hidden;
int __aether_path_room_request(struct aether_posix_control *control,
                               const char *path, void *room, size_t room_size,
                               size_t *used, struct aether_completion *details,
                               aether_handle_t *file) attribute_hidden;
/* The same request with a *second path* after the first instead of a room for
   the answer: the shape a link, a rename and a symlink have. Both names are
   sent, end to end with a null after each. */
int __aether_path_pair_request(struct aether_posix_control *control,
                               const char *first,
                               const char *second) attribute_hidden;
ssize_t __aether_xattr(uint32_t operation, const char *path, uint64_t selector,
                       const char *name, const void *value, void *room,
                       size_t size, int flags) attribute_hidden;

/* The name in a socket address, when that name is one a path resolves: the
   `sun_path` of an `AF_UNIX` address that does not begin with the null an
   abstract name begins with, ending at the length the caller gave and with a
   null written in when the caller's name did not end itself -- which is what
   Linux does for a caller that passed the length of the *name* rather than of
   the array around it. 0 on success, -1 when the address is not one of those
   and the family is what has to read it. */
int __aether_socket_name(const struct sockaddr *address, socklen_t length,
                         char name[AETHER_POSIX_PATH_MAX]) attribute_hidden;

/* What the server's view says about a descriptor: the object behind it, the
   flags it was opened with, the process's own identity. Reading the view is a
   read of a page the client already has, so this costs no request. */
int __aether_posix_state(uint32_t descriptor,
                         struct aether_posix_snapshot *snapshot)
    attribute_hidden;

/* `umask` is updated in the server's shared filesystem context. */
mode_t __aether_umask(mode_t mask) attribute_hidden;
int __aether_group_count(uint32_t *count) attribute_hidden;
/* The process itself or its parent, answered from the shared view. */
int __aether_own_id(pid_t pid, int session, pid_t *id) attribute_hidden;

/* A buffer the server may read from and write into, made once per thread.
   Every transfer of a file's bytes that the server performs itself goes
   through it, and independent regions let concurrent requests keep their
   contents until their answers arrive. */
int __aether_scratch(void **address, size_t *capacity) attribute_hidden;
int __aether_copy_out(void *destination, const void *source,
                      size_t size) attribute_hidden;

/* Which process a descriptor watches, for a descriptor that watches one --
   a pidfd. The number is read out of the descriptor's own `fdinfo`, which is
   the one place this system writes it; anything that is not a pidfd has no
   such line and is answered as a descriptor that is not one. */
int __aether_pidfd_watched(int descriptor, pid_t *pid) attribute_hidden;

/* The handle of that same region, for a caller that has to name it in a
   request. It is only valid once `__aether_scratch` has been called. */
aether_handle_t __aether_scratch_memory(void) attribute_hidden;
void __aether_scratch_thread_exit(void) attribute_hidden;

/* The process's own control channel, and zero until the connection is open.
   This is the channel a request is sent on when it is about the process rather
   than about a file -- the signal server's connect is the one of those -- and
   it is the connection's to hand out rather than the caller's to make. */
aether_handle_t __aether_control_channel(void) attribute_hidden;

/* Move bytes between a caller's buffer and the scratch region, one bounded
   request at a time, in the direction the operation names: `FD_READ_DATA`
   brings them out of the server, `FD_WRITE_DATA` puts them in. The position
   sent is `AETHER_POSIX_AT_DESCRIPTOR`, which follows the descriptor's own --
   which the server keeps, and which is what makes the requests in the loop
   consecutive without the client tracking anything. */
int __aether_fd_transfer(uint32_t operation, int descriptor, void *buffer,
                         size_t size, ssize_t *actual) attribute_hidden;

/* The same at a position named for this call alone, which the descriptor's own
   is left at: `pread`, one request per bounded pass rather than a seek on
   either side of a read. `AETHER_POSIX_AT_DESCRIPTOR` is the plain transfer. */
int __aether_fd_transfer_at(uint32_t operation, int descriptor, void *buffer,
                            size_t size, uint64_t position,
                            ssize_t *actual) attribute_hidden;

/* One request whose region is a blob of the caller's own bytes and nothing
   else: an address on its way to a socket, which the server reads and does not
   write back. The region ends where the blob does, which is how the server
   knows how long it is. */
int __aether_region_request(struct aether_posix_control *control,
                            const void *bytes, size_t length) attribute_hidden;

/* What a socket calls its own end or its far end. `peer` says which of the two
   is being asked about, and the answer comes back in whichever of the two
   shapes the server uses: an `AF_UNIX` path, or the family's own structure.
   `getsockname` and `getpeername` are this function with that number changed.
 */
int __aether_socket_address(int descriptor, int peer, struct sockaddr *address,
                            socklen_t *length) attribute_hidden;

/* A message, from the `msghdr` `sendmsg` was given or into the one `recvmsg`
   was given. The two are separate rather than one with a direction because
   what a caller means by them differs: one gathers the caller's iovecs and
   reads the caller's control data, the other scatters and writes. */
int __aether_message_send(int descriptor, const struct msghdr *message,
                          int flags, ssize_t *actual) attribute_hidden;
int __aether_message_receive(int descriptor, struct msghdr *message, int flags,
                             ssize_t *actual) attribute_hidden;

/* hangup returns AETHER_POSIX_POLL_HANGUP/READ_HANGUP bits.
   Unknown descriptors return EBADF, translated to POLLNVAL by poll. */
int __aether_fd_poll(int descriptor, int writing, int *ready, int *hangup,
                     int *failed) attribute_hidden;

/* Read/write notification generations for shared rings, or the mount-table
   generation in the read slot. Zero means there is no generation to compare. */
int __aether_fd_stamp(int descriptor, uint64_t *stamp,
                      uint64_t *write_stamp) attribute_hidden;

/* Build a `struct stat` from the six words a PATH_STAT, OPEN, FD_DATA or
   CHOWN reply carried, and the device number that came beside them. `inode`
   is passed separately because a reply never carries it: the descriptor's own
   view entry already holds it, and the client reads it from there. */
int __aether_stat_fill(struct stat *status, uint64_t inode, uint64_t size,
                       uint64_t mode_links, uint64_t owners, uint64_t modified,
                       uint64_t device, uint64_t mount) attribute_hidden;

/* `fstat`, by the two requests it takes: the view entry for the inode, and
   FD_DATA for everything else. A negative descriptor is refused here rather
   than by the server, which would answer about a descriptor number that has
   no meaning. */
int __aether_fd_stat(int descriptor, struct stat *status) attribute_hidden;
int __aether_fd_stat_metadata(int descriptor, struct stat *status,
                              uint32_t *flags) attribute_hidden;

/* `stat`/`lstat`, which are the same request with one bit between them: the
   server stats a path and says whether to follow a final symbolic link.
   `directory` is the handle `__aether_directory` returns for the descriptor
   the path is relative to, and is ignored for an absolute path. */
int __aether_path_stat(int directory, const char *path, int nofollow,
                       struct stat *status) attribute_hidden;
int __aether_path_stat_metadata(int directory, const char *path, int nofollow,
                                struct stat *status,
                                uint32_t *flags) attribute_hidden;

/* `open` and `openat`, which are one request: the flags travel as three words
   -- what may be done with the file, what the descriptor should be, and what
   the open should do to what it finds -- and the answer is the descriptor the
   server made. A flag with no counterpart here is refused rather than
   dropped; see the implementation for the two that are not. */
int __aether_open_at(int directory, const char *path, int flags, mode_t mode,
                     int *descriptor) attribute_hidden;

/* The directory handle a path request names. The server numbers a process's
   directories itself, from one, and zero means the working directory -- which
   is not `AT_FDCWD` on this side, so the translation happens here once. */
uint64_t __aether_directory(int descriptor) attribute_hidden;

/* What the filesystem a path or a descriptor names holds. `type` receives the
   kind of filesystem, which the reply carries in its flag word because the six
   argument slots are already the six numbers. */
int __aether_path_statfs(const char *path, struct statfs *space,
                         uint32_t *type) attribute_hidden;
int __aether_fd_statfs(int descriptor, struct statfs *space,
                       uint32_t *type) attribute_hidden;

/* The memory a memfd stands for, as a handle in this program. It is the
   memory object itself and not a copy, which is what makes a mapping of it
   shared with every other program that maps the same memfd. A descriptor that
   is not a memfd is not a failure but the answer "no": the server refuses the
   question and the refusal comes back as it was. `used` is how much of the
   object is the file and `capacity` how much there is room for. */
int __aether_memfd_memory(int descriptor, aether_handle_t *memory,
                          uint64_t *used, uint64_t *capacity) attribute_hidden;
int __aether_file_memory(int descriptor, int writable, aether_handle_t *memory,
                         uint64_t *used, uint64_t *capacity,
                         uint32_t *access) attribute_hidden;
int __aether_file_sync(int descriptor, uint64_t offset,
                       size_t length) attribute_hidden;
int __aether_memfd_seals(int descriptor, uint32_t command, uint32_t seals,
                         uint32_t *result) attribute_hidden;
/* A close-on-exec memfd whose reads at its position answer ENODATA, which is
   what an emulated mount context is read through. */
int __aether_fs_context_create(const char *name) attribute_hidden;

/* The directory entries a descriptor is standing on. `used` answers with how
   many bytes of `buffer` were written, which is at most `size`; a count of
   zero is the end of the directory and not an error. One entry at a time is
   not an option -- the server reads a whole block per request -- so this is
   the block interface, not a `readdir`. */
int __aether_read_directory(int descriptor, void *buffer, size_t size,
                            size_t *used) attribute_hidden;

/* The timers a program makes for itself, which is five requests and four
   helpers: `SETTIME` and `GETTIME` are one request from either side of the
   setting, so they share one.

   The number that names a timer in all of them is the server's, invented at
   `CREATE` in the same argument the caller reads it from, and it is handed
   back unchanged. What does not travel with it is the clock the program chose:
   the request has no room for one, which is why `timer_create` in this
   directory accepts only `CLOCK_REALTIME` and why `timer_settime` is where an
   absolute deadline becomes the distance the server is told. */
int __aether_timer_make(uint64_t signal, uint64_t *number) attribute_hidden;
int __aether_timer_drop(uint64_t number) attribute_hidden;
int __aether_timer_overrun(uint64_t number, uint64_t *overrun) attribute_hidden;
int __aether_timer_read(
    uint64_t number, struct aether_posix_itimerspec *standing) attribute_hidden;
int __aether_timer_arm(
    uint64_t number, const struct aether_posix_itimerspec *setting,
    struct aether_posix_itimerspec *previous) attribute_hidden;

/* Fill `buffer` with the path of the working directory, with its null, and
   answer with how many bytes that took. */
int __aether_getcwd(char *buffer, size_t size, size_t *used) attribute_hidden;

/* A fork does not copy the connection, only the handles to it: the child is a
   process the server already knows, and what it must not inherit is the
   reading role, which it does not hold.

   `endpoint` is the channel the server handed the child's own thread, which
   is the one its connection has to be made on -- the handle the child
   inherited names its parent's channel and is not its to use. The connection
   is dropped and made again, which is why this is called before the child
   tells the server it is ready to run. */
void __aether_posix_fork(aether_handle_t endpoint) attribute_hidden;

/* The two halves of a fork that are C. The assembly in `arch_fork.S` calls
   each one on the side of the fork it belongs to; see `aether-fork.c`. */
pid_t __aether_fork_request(void *entry, void *stack) attribute_hidden;
pid_t __aether_clone_request(void *entry, void *stack,
                             const struct clone_args *args) attribute_hidden;
pid_t __aether_fork_child(aether_handle_t endpoint) attribute_hidden;
pid_t __aether_clone_child(aether_handle_t endpoint,
                           const struct clone_args *args) attribute_hidden;
pid_t __aether_arch_clone(const struct clone_args *args) attribute_hidden;
int __aether_clone_args(struct clone_args *args, const void *input,
                        size_t size) attribute_hidden;
long __aether_clone3(const void *input, size_t size) attribute_hidden;
int __aether_prctl(int option, unsigned long second, unsigned long third,
                   unsigned long fourth, unsigned long fifth) attribute_hidden;
int __aether_linux_seccomp(unsigned int operation, unsigned int flags,
                           const void *argument) attribute_hidden;
int __aether_clone_callback(const struct clone_args *args,
                            int (*function)(void *),
                            void *argument) attribute_hidden;
int __aether_clone_thread(struct clone_args *args, int (*function)(void *),
                          void *argument) attribute_hidden;

/* Everything the port keeps between calls, in one object: the connection, the
   calls waiting on it, and the three words the reader is found by.

   There is one of these in a *process*, and that is not the same thing as one
   per image. A program whose libraries are loaded at run time has two objects
   that reach the server -- `ld.so` reads each library's file before it is
   mapped -- and the server answers a process. Its own rule is what makes this
   a requirement rather than a tidiness: a second connection for one process
   is refused rather than answered, which is what `tests/user/posix.c` asks a
   second `aether_posix_open` for. The library's first request would be the
   last one that reached anything, and every call after it would be told the
   reason the connection failed.

   So the object lives in the loader and the shared library only refers to it,
   which is the shape glibc gives as `_rtld_global` and for the same reason.
   `aether-posix-state.c` defines it, `sysdep-dl-routines` in `Makefile` is
   what puts that file in ld.so and in the static library but not in
   `libc.so.6`, and the `ld` node of `Versions` is what exports the name from
   the loader -- which is the definition the reference `libc.so.6` carries is
   answered by at start-up. Nothing has to be done for the static case: there
   is one image, and the definition is in it. */
struct request;

struct aether_posix_connection {
    /* The connection itself: the queue answers come back on, the session they
       are asked down, and the server's own view of this process. */
    struct aether_posix_client client;

    /* Which of the four states in `aether-posix.c` the connection is in, and
       why it is not open when it is not -- an errno code, which every call
       after a failure fails with. Only one thread opens it; the others wait
       on the state word, which is why it is an unsigned int and not a bool:
       the kernel's futex takes a word and a value. */
    unsigned int state;
    int error;

    /* This process's own id, which half of every cookie is made of. Read once,
       from the server's view of the process. */
    uint32_t process;

    /* One reusable path/directory buffer; concurrent calls use private ones. */
    aether_handle_t request_memory;
    uintptr_t request_mapping;
    unsigned int request_busy;

    /* The channel a forked child was handed in place of the one in its
       bootstrap record. Zero in a process the server started, which is every
       process but a child of a fork. */
    aether_handle_t fork_endpoint;

    /* The one mutex. It guards the call list and the connection, and nothing
       else: no wait is ever held under it. */
    unsigned int lock;

    /* The calls in flight, newest first. Each one lives on the stack of the
       call that made it, which is the frame that is waiting anyway. */
    struct request *requests;
    /* How many of those there are. The reader asks this without the lock, and
       the only thing it is asked is whether anybody else could be asleep. */
    unsigned int request_count;
    /* Whether a turn is reading the queue. What it is for is the ordinary
       case -- one reader at a time is one claim per message -- and not
       safety: see `take_reading`. */
    unsigned int reading;
    /* Bumped whenever anything a sleeping thread is waiting to look at has
       changed: an answer put into a call, or the connection given up on. A
       thread that means to sleep reads this first and sleeps on the value it
       read, so an event that falls between the look and the sleep is
       something it sees rather than sleeps through. */
    unsigned int progress;
    /* The connection is not to be trusted, and this is why. Every call after
       it fails with it. */
    int broken;
};

extern struct aether_posix_connection __aether_posix_connection;

/* The process's shared view; valid once `__aether_connect` has succeeded. */
static inline const struct aether_posix_view *__aether_view(void) {
    return (const struct aether_posix_view *)(uintptr_t)
        __aether_posix_connection.client.view_address;
}

#endif /* aether-posix.h */
