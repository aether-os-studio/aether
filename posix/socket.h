#ifndef POSIX_SOCKET_H
#define POSIX_SOCKET_H

#include <aether/posix.h>
#include <aether/stream.h>
#include <stdbool.h>

/* The process a socket's peer is, for the credentials it is described by. */
struct posix_process;
struct posix_request;
struct posix_description;
struct posix_socket;
struct posix_peer_credentials {
    int32_t pid;
    uint32_t uid;
    uint32_t gid;
};
/* Linux sockaddr_un wire representation. Abstract names may contain NULs. */
struct posix_unix_address {
    uint16_t family;
    char path[108];
};
size_t posix_socket_unix_source(const struct posix_socket *socket,
                                struct posix_unix_address *address);
struct unix_listener;
struct posix_pipe;
struct posix_inet_socket;
struct posix_poll_state;
struct posix_poll_state *posix_socket_poll_source(struct posix_socket *);

/* What a socket can do beyond moving bytes. */
struct posix_socket_ops {
    const char *name;
    /* A value the caller supplied, or the room for one that is being asked for.
     */
    int (*setsockopt)(struct posix_socket *socket, uint32_t level,
                      uint32_t option, const void *value, size_t length);
    int (*getsockopt)(struct posix_socket *socket, uint32_t level,
                      uint32_t option, void *value, size_t capacity,
                      size_t *length);
    /* Giving the socket a name in the filesystem, and reaching the socket a
     * name belongs to. */
    int (*bind)(struct posix_socket *socket, struct posix_process *process,
                const char *path);
    /* The same thing for a family whose address is not a name: the bytes the
     * caller wrote, exactly as long as it says. */
    int (*bind_address)(struct posix_socket *socket,
                        struct posix_process *process, const void *address,
                        size_t length);
    int (*listen)(struct posix_socket *socket, uint32_t backlog,
                  const struct posix_process *process);
    int (*connect)(struct posix_socket *socket, const char *path,
                   const struct posix_description *target,
                   struct posix_process *process, uint32_t descriptor);
    /* And the same thing for reaching one. */
    int (*connect_address)(struct posix_socket *socket, const void *address,
                           size_t length, struct posix_process *process,
                           uint32_t descriptor);
    /* The far end of a connection that is waiting. */
    int (*accept)(struct posix_socket *socket, struct posix_process *process,
                  uint32_t status, uint32_t flags, uint32_t *descriptor,
                  uint32_t *peer);
    /* The name this socket answers to, or the one its peer does. */
    int (*address)(const struct posix_socket *socket, bool peer, void *address,
                   size_t capacity, size_t *length, bool *structured);
    /* Whether a connection is waiting to be accepted, which is the one thing a
     * listening socket is asked that a connected one has no answer to. */
    bool (*pending)(const struct posix_socket *socket);
    /* A family that holds something of its own lets go of it here. */
    void (*close)(struct posix_socket *socket);
};

/* The options a socket is a socket for, as opposed to the ones that are a
 * value. */
#define POSIX_SOCKET_LINGER 0x1U
#define POSIX_SOCKET_KEEPALIVE 0x2U
#define POSIX_SOCKET_REUSEADDR 0x4U
#define POSIX_SOCKET_PASSCRED 0x8U
#define POSIX_SOCKET_TIMESTAMP 0x10U

/* The kinds of socket, in Linux's numbering -- which is not this system's to
 * choose, because a program asks for one of them by name and the number is what
 * crosses the boundary. */
#define POSIX_SOCKET_STREAM 1U
#define POSIX_SOCKET_DGRAM 2U
#define POSIX_SOCKET_RAW 3U
#define POSIX_SOCKET_SEQPACKET 5U

/* A socket, apart from the bytes it carries. */
struct posix_socket {
    const struct posix_socket_ops *ops;
    uint32_t domain;
    uint32_t type;
    uint32_t protocol;
    uint32_t options;
    size_t send_buffer;
    size_t receive_buffer;
    struct ubpf_instruction *filter;
    size_t filter_count;
    /* Who is on the other end. */
    struct posix_peer_credentials peer;
    /* The name this socket has been given, if it has one. */
    struct unix_listener *listener;
    /* Where the messages addressed to this socket are put, for a socket that
     * was made to receive them rather than to be connected. */
    struct posix_pipe *inbox;
    struct posix_pipe_end *inbox_end;
    /* Where a socket that was connected to a name sends, for the kind of socket
     * whose connection is an address rather than a conversation. */
    char *destination;
    struct posix_inet_socket *inet;
};

/* `peer` is the process on the other end of the pair being made. */
int posix_socket_init(struct posix_socket *socket, uint32_t domain,
                      uint32_t type, uint32_t protocol,
                      const struct posix_process *peer);
/* A socket of its own for a description to hold, copied from `shape`, or null
 * when there is no room for one. */
struct posix_socket *posix_socket_alloc(const struct posix_socket *shape);
/* Give a description's socket back, closing what it held. */
void posix_socket_free(struct posix_socket *socket);
void posix_socket_close(struct posix_socket *socket);
int posix_socket_setsockopt(struct posix_socket *socket, uint32_t level,
                            uint32_t option, const void *value, size_t length);

/* A setsockopt or a getsockopt, as it arrives: the descriptor's socket answers
 * it and the value moves in or out through the request's memory. */
int posix_socket_request(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion,
                         uint32_t page);

/* The naming operations, as they arrive. */
int posix_socket_create(struct posix_process *process, uint32_t status,
                        uint32_t flags, uint32_t domain, uint32_t type,
                        uint32_t protocol);
int posix_socket_bind(struct posix_process *process, uint64_t descriptor,
                      const char *path, const char *original);
/* A bind whose address is bytes rather than a name, as it arrives: the bytes
 * are in the memory the request carries, the way a socket option's value is,
 * and for the same reason -- there is nothing here to resolve and nothing for
 * the file layer to see. */
int posix_socket_bind_address(struct posix_process *process,
                              struct aether_posix_control *control,
                              aether_handle_t memory,
                              const struct aether_completion *completion,
                              uint32_t page);
int posix_socket_connect(struct posix_process *process, uint64_t descriptor,
                         const char *path,
                         const struct posix_description *target);
struct unix_listener *posix_socket_path_hold(uint64_t node);
void posix_socket_path_put(struct unix_listener *listener);
/* And the other door into a connect: an address that is bytes rather than a
 * name, arriving the way a bind's does and for the same reason. */
int posix_socket_connect_address(struct posix_process *process,
                                 struct aether_posix_control *control,
                                 aether_handle_t memory,
                                 const struct aether_completion *completion,
                                 uint32_t page);
int posix_socket_listen(struct posix_process *process, uint64_t descriptor,
                        uint32_t backlog);
/* Stop one direction of a connected socket. */
int posix_socket_shutdown(struct posix_process *process, uint64_t descriptor,
                          uint32_t how);
/* `accepted` is the descriptor the connection is installed as, and `peer` the
 * process on the other end of it. */
int posix_socket_accept(struct posix_process *process, uint64_t descriptor,
                        uint32_t status, uint32_t flags, uint32_t *accepted,
                        uint32_t *peer,
                        const struct aether_completion *completion);
/* Whether a connection is waiting on this listening socket now, which is the
 * question a parked accept asks again each time the pass over the waiting
 * requests comes round. */
bool posix_socket_accept_ready(struct posix_process *process,
                               uint64_t descriptor);
bool posix_socket_connect_ready(const struct posix_request *request);
void posix_socket_connect_release(struct posix_request *request);
int posix_socket_address(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion,
                         uint32_t page);

/* Where a message sent to a name goes: the ring of the socket bound to that
 * path. */
/* The same for a name this family keeps rather than one a directory holds. */
int posix_socket_inbox_held(const char *name, size_t length,
                            struct posix_pipe **ring);
/* Where a message a program addressed is to go. */
int posix_socket_addressed_destination(struct posix_process *process,
                                       uint64_t descriptor, const void *address,
                                       size_t length, const void *payload,
                                       size_t payload_length,
                                       struct posix_pipe **ring);
/* Where a socket that was connected to a name sends, for a caller that named no
 * address: the name is resolved again here, and `ring` is what it leads to now.
 */
int posix_socket_destination(const struct posix_process *process,
                             uint64_t descriptor, struct posix_pipe **ring);
bool posix_socket_send_resolves_name(const struct posix_process *process,
                                     uint64_t descriptor, bool addressed);
/* Whether the socket a descriptor names answered the readiness question itself.
 */
bool posix_socket_poll(const struct posix_process *process, uint32_t descriptor,
                       uint32_t direction, int *ready, uint32_t *net_events);
int posix_socket_poll_state(struct posix_process *,
                            struct aether_posix_control *, uint32_t page);
/* A name that has been taken out of the filesystem. */
void posix_socket_unbind(uint64_t node);

/* The two groups this family of socket has, which are Linux's: what the kernel
 * says about the machine's devices, and what the daemon that has finished with
 * one says about it. */
#define NETLINK_GROUP_KERNEL 0x1U
#define NETLINK_GROUP_UDEV 0x2U

/* Hand one device event to the sockets that asked for the machine's events. */
size_t posix_netlink_uevent(const void *record, size_t length,
                            struct posix_socket *only, uint32_t groups);

/* Which of the three names from POSIX this system answers to, or null when they
 * name a kind of socket it does not have. */
const struct posix_socket_ops *
posix_socket_ops_for(uint32_t domain, uint32_t type, uint32_t protocol);

#endif
