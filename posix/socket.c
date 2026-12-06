#include "socket.h"
#include <aether/bpf.h>
/* After `socket.h`, not before: `state.h` is what includes `socket.h`, so this
 * file waits until the socket is a complete type before asking for the
 * descriptor that holds one. */
#include "state.h"
#include "credential.h"
#include "files.h"
#include "pipe.h"
#include "vfs.h"
#include "nodes.h"
#include "uevent.h"
#include "inet.h"
#include "poll-state.h"
#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* The numbers are POSIX's and so are the names, but they are repeated here
 * rather than taken from a header because this server does not include the C
 * library's: what crosses the boundary is a pair of numbers the client already
 * checked, and the check on this side is that they are the pair this system
 * has. */
#define AF_UNIX 1U
#define AF_INET 2U
#define AF_INET6 10U
#define AF_NETLINK 16U
#define AF_PACKET 17U

#define SOCK_STREAM 1U
#define SOCK_DGRAM 2U

#define IPPROTO_TCP 6U
#define IPPROTO_UDP 17U
#define IPPROTO_ICMP 1U
#define IPPROTO_ICMPV6 58U

#define SOL_SOCKET 1U

#define SO_REUSEADDR 2U
#define SO_TYPE 3U
#define SO_ERROR 4U
#define SO_SNDBUF 7U
#define SO_RCVBUF 8U
#define SO_SNDBUFFORCE 32U
#define SO_RCVBUFFORCE 33U
#define SO_KEEPALIVE 9U
#define SO_LINGER 13U
#define SO_PASSCRED 16U
#define SO_PEERCRED 17U
#define SO_TIMESTAMP 29U
#define SO_TIMESTAMPNS 35U
#define SO_ACCEPTCONN 30U
#define SO_PROTOCOL 38U
#define SO_DOMAIN 39U
#define SO_COOKIE 57U
#define SO_ATTACH_FILTER 26U
#define SO_DETACH_FILTER 27U

/* How much a caller may ask the buffers to be. */
#define SOCKET_BUFFER AETHER_STREAM_MAX_TRANSFER

/* A socket that answers to a name, which is also a name that may be served. */
/* How many connections may be waiting to be accepted on one listener. */
#define UNIX_BACKLOG_LIMIT 32U
/* How long a path this server will bind may be. */
#define UNIX_PATH_MAX 256U

/* A connection that has been made and not yet accepted: the far end of it, and
 * the process that connected. */
struct unix_pending {
    struct posix_pipe_end *end;
    struct posix_peer_credentials peer;
};

/* How much room the name has, and where in the address it starts. */
#define POSIX_UNIX_PATH_ROOM                                                   \
    ((size_t)sizeof(((struct posix_unix_address *)0)->path))
/* Where the name starts: the size of the one field before it, which is also
 * where it starts, because a `char` array takes no alignment the family does
 * not already have. */
#define POSIX_UNIX_PATH_AT                                                     \
    ((size_t)sizeof(((struct posix_unix_address *)0)->family))

/* The room an address needs at most, across every family here: what a region
 * carrying one has to be able to hold. */
#define SOCKET_ADDRESS_MAX (POSIX_UNIX_PATH_AT + POSIX_UNIX_PATH_ROOM)

/* The name a socket answers to, and the connections waiting under it. */
struct unix_listener {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_poll_state poll;
    /* The filesystem entry that is the name, or zero once the name has been
     * taken away -- an unlinked socket is still a socket and still accepts what
     * is already queued on it, and is simply no longer reachable by any name,
     * which is what zero here means. */
    uint64_t node;
    /* Abstract name bytes or the pathname supplied by bind. */
    bool held;
    size_t name_length;
    char bound_name[UNIX_PATH_MAX];
    struct posix_peer_credentials credentials;
    uint32_t backlog;
    uint32_t options;
    bool listening;
    unsigned int count;
    unsigned int head;
    struct unix_pending waiting[UNIX_BACKLOG_LIMIT];
    /* The writing end of the ring the binding socket reads messages out of, for
     * a socket that was bound to receive them. */
    struct posix_pipe_end *inbox;
};

/* The names this server answers to, in a pool rather than a table of fixed
 * length. */
#define UNIX_LISTENER_CHUNK 8U
static struct session_pool listener_pool = {.live = NULL,
                                            .free = NULL,
                                            .table = NULL,
                                            .table_capacity = 0,
                                            .next_id = 0,
                                            .id_limit = (size_t)-1,
                                            .element_size =
                                                sizeof(struct unix_listener),
                                            .chunk = UNIX_LISTENER_CHUNK,
                                            .live_count = 0};

/* The listener bound to a node, with the pool's lock held by the caller. */
static struct unix_listener *listener_find_locked(uint64_t node) {
    for (struct session_link *link = listener_pool.live; link != NULL;
         link = link->next) {
        struct unix_listener *listener = (struct unix_listener *)link;
        if (listener->node == node)
            return listener;
    }
    return NULL;
}

static struct unix_listener *listener_find(uint64_t node) {
    if (node == 0)
        return NULL;
    /* The answer is held for the caller, because the lock that found it goes
     * back as this returns and the socket that made the listener can be closed
     * while the caller is still talking to it. */
    ulock_lock(&listener_pool.lock);
    struct unix_listener *found = listener_find_locked(node);
    session_pool_hold_locked(&listener_pool, found);
    ulock_unlock(&listener_pool.lock);
    return found;
}

struct unix_listener *posix_socket_path_hold(uint64_t node) {
    return listener_find(node);
}

void posix_socket_path_put(struct unix_listener *listener) {
    session_pool_put(&listener_pool, listener);
}

/* The socket answering to a name the family keeps. */
static struct unix_listener *listener_find_held(const char *name,
                                                size_t length) {
    struct unix_listener *found = NULL;
    ulock_lock(&listener_pool.lock);
    for (struct session_link *link = listener_pool.live; link != NULL;
         link = link->next) {
        struct unix_listener *listener = (struct unix_listener *)link;
        if (!listener->held || listener->name_length != length)
            continue;
        if (memcmp(listener->bound_name, name, length) == 0) {
            found = listener;
            break;
        }
    }
    session_pool_hold_locked(&listener_pool, found);
    ulock_unlock(&listener_pool.lock);
    return found;
}

/* A listener to fill in, zeroed. */
static struct unix_listener *listener_claim(void) {
    size_t id = 0;
    return session_pool_acquire(&listener_pool, &id);
}

/* A listener that is being let go of. */
static void listener_release(struct unix_listener *listener) {
    if (listener == NULL)
        return;
    /* What is waiting is taken out of the list under the lock and closed
     * outside it: closing a connection reaches the streams, the ends and the
     * requests behind them, and none of that may be done holding a lock every
     * connect and accept wants. */
    struct posix_pipe_end *waiting[UNIX_BACKLOG_LIMIT];
    unsigned int count = 0;
    ulock_lock(&listener_pool.lock);
    listener->listening = false;
    listener->node = 0;
    listener->held = false;
    for (unsigned int index = 0; index < listener->count; ++index) {
        unsigned int slot = (listener->head + index) % UNIX_BACKLOG_LIMIT;
        waiting[count++] = listener->waiting[slot].end;
        listener->waiting[slot] = (struct unix_pending){0};
    }
    listener->head = 0;
    listener->count = 0;
    posix_poll_dispose(&listener->poll);
    ulock_unlock(&listener_pool.lock);
    for (unsigned int index = 0; index < count; ++index)
        posix_pipe_close(waiting[index]);
    /* A name that is being let go of is one a message can no longer be
     * addressed to, so the end a sender would have put one through goes with
     * it. */
    if (listener->inbox != NULL) {
        posix_pipe_close(listener->inbox);
        listener->inbox = NULL;
    }
    /* The room goes back to the pool, which clears it: the fields above are
     * emptied again by that, and this is the one place a listener stops
     * existing -- its socket is what holds it, and this is called when that
     * socket is closed. */
    session_pool_release(&listener_pool, listener);
}

/* A path, as the filesystem holding the entry writes it. */
static int node_path(uint64_t identifier, char *path, size_t capacity) {
    if (posix_nodes_owns(identifier))
        return posix_nodes_path(identifier, path, capacity);
    void *context;
    const struct posix_filesystem *filesystem =
        posix_vfs_owner(identifier, &context);
    if (filesystem == NULL || filesystem->path == NULL)
        return AETHER_NOT_SUPPORTED;
    return filesystem->path(context, identifier, path, capacity);
}

static int unix_bind(struct posix_socket *socket, struct posix_process *process,
                     const char *path);
static int unix_bind_address(struct posix_socket *socket,
                             struct posix_process *process, const void *address,
                             size_t length);
static int unix_connect_address(struct posix_socket *socket,
                                const void *address, size_t length,
                                struct posix_process *process,
                                uint32_t descriptor);
static int unix_dgram_bind(struct posix_socket *socket,
                           struct posix_process *process, const char *path);
static int unix_dgram_bind_address(struct posix_socket *socket,
                                   struct posix_process *process,
                                   const void *address, size_t length);
static int unix_listen(struct posix_socket *socket, uint32_t backlog,
                       const struct posix_process *process);
static int unix_inbox(const struct posix_process *process, const char *path,
                      struct posix_pipe **ring);
static int unix_connect(struct posix_socket *socket, const char *path,
                        const struct posix_description *target,
                        struct posix_process *process, uint32_t descriptor);
static int unix_dgram_connect(struct posix_socket *socket, const char *path,
                              const struct posix_description *target,
                              struct posix_process *process,
                              uint32_t descriptor);
static int unix_accept(struct posix_socket *socket,
                       struct posix_process *process, uint32_t status,
                       uint32_t flags, uint32_t *descriptor, uint32_t *peer);
/* Named here because a connect arrives through two doors -- one for a name in
 * the filesystem and one for a name the family keeps -- and both of them end in
 * this, which is defined beside the one that comes first. */
static int unix_pair(struct unix_listener *listener, uint64_t node,
                     struct posix_process *process, uint32_t descriptor);
static int unix_address(const struct posix_socket *socket, bool peer,
                        void *address, size_t capacity, size_t *length,
                        bool *structured);
static bool unix_pending(const struct posix_socket *socket);
static void unix_close(struct posix_socket *socket);

/* The options every socket has rather than the ones its family has. */
static int socket_setsockopt(struct posix_socket *socket, uint32_t level,
                             uint32_t option, const void *value, size_t length);
static int socket_getsockopt(struct posix_socket *socket, uint32_t level,
                             uint32_t option, void *value, size_t capacity,
                             size_t *length);

/* A Unix socket, which is the only family here and therefore the only table. */
static const struct posix_socket_ops unix_ops = {
    .name = "unix",
    .setsockopt = socket_setsockopt,
    .getsockopt = socket_getsockopt,
    .bind = unix_bind,
    /* Both doors, because a Unix socket answers to both kinds of name: one in a
       directory, which the file layer resolves, and one the family keeps, which
       nothing but this table can. */
    .bind_address = unix_bind_address,
    .listen = unix_listen,
    .connect = unix_connect,
    .connect_address = unix_connect_address,
    .accept = unix_accept,
    .address = unix_address,
    .pending = unix_pending,
    .close = unix_close};

/* A Unix socket of the other kind: messages rather than a conversation. */
static const struct posix_socket_ops unix_dgram_ops = {
    .name = "unix-dgram",
    .setsockopt = socket_setsockopt,
    .getsockopt = socket_getsockopt,
    .bind = unix_dgram_bind,
    /* Both doors, as the stream table has them: a datagram socket answers to a
       path and to a name the family keeps, and a bind that was answered for one
       of them and refused for the other was a socket this server half knew. */
    .bind_address = unix_dgram_bind_address,
    .connect = unix_dgram_connect,
    .address = unix_address,
    .close = unix_close};

/* The numbers are POSIX's and so are the names, repeated here for the reason
 * the Unix ones above are: what crosses the boundary is a pair of numbers the
 * client already checked, and the check on this side is that they are the pair
 * this system has. */
#define AF_NETLINK 16U
#define AF_PACKET 17U
#define NETLINK_ROUTE 0U
#define NETLINK_GENERIC 16U
#define NETLINK_KOBJECT_UEVENT 15U

/* What a netlink address is: a family, a port id, and a set of groups to
 * receive from. */
struct posix_netlink_address {
    uint16_t family;
    uint16_t padding;
    uint32_t port;
    uint32_t groups;
};

/* A socket may be listening to what the kernel has to say. */

/* A socket that receives the machine's events. */
struct netlink_listener {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_socket *socket;
    struct posix_pipe_end *source;
    uint32_t port;
    uint32_t groups;
};

#define NETLINK_LISTENER_CHUNK 8U
static struct session_pool netlink_pool = {.live = NULL,
                                           .free = NULL,
                                           .table = NULL,
                                           .table_capacity = 0,
                                           .next_id = 0,
                                           .id_limit = (size_t)-1,
                                           .element_size =
                                               sizeof(struct netlink_listener),
                                           .chunk = NETLINK_LISTENER_CHUNK,
                                           .live_count = 0};

/* The listener that keeps a socket's events, with the pool's lock held by the
 * caller -- for the callers that write a field of it, where a pointer found
 * under the lock and written after it would be racing with every other search
 * for the same listener. */
static struct netlink_listener *
netlink_listener_of_locked(const struct posix_socket *socket) {
    for (struct session_link *link = netlink_pool.live; link != NULL;
         link = link->next) {
        struct netlink_listener *listener = (struct netlink_listener *)link;
        if (listener->socket == socket)
            return listener;
    }
    return NULL;
}

static struct netlink_listener *
netlink_listener_of(const struct posix_socket *socket) {
    ulock_lock(&netlink_pool.lock);
    struct netlink_listener *found = netlink_listener_of_locked(socket);
    session_pool_hold_locked(&netlink_pool, found);
    ulock_unlock(&netlink_pool.lock);
    return found;
}

/* Give a socket an address: which port it is reached by, and which groups of
 * events it wants. */
static int netlink_bind(struct posix_socket *socket,
                        struct posix_process *process, const void *address,
                        size_t length) {
    if (length < sizeof(struct posix_netlink_address))
        return AETHER_INVALID;
    struct posix_netlink_address named;
    memcpy(&named, address, sizeof(named));
    if (named.family != AF_NETLINK)
        return AETHER_POSIX_NOT_SUPPORTED;
    if (named.port != 0)
        return AETHER_POSIX_ADDRESS_IN_USE;
    if (socket->inbox != NULL)
        return AETHER_INVALID;
    /* The room and the port are one step under one hold, because a port is only
     * free until somebody else takes it: a search that gave the lock up before
     * recording what it found would be a search two sockets can win. */
    size_t id = 0;
    ulock_lock(&netlink_pool.lock);
    struct netlink_listener *entry =
        session_pool_acquire_locked(&netlink_pool, &id);
    if (entry != NULL) {
        uint32_t port = process->pid != 0 ? process->pid : 1;
        for (;;) {
            bool taken = false;
            for (struct session_link *link = netlink_pool.live; link != NULL;
                 link = link->next) {
                const struct netlink_listener *other =
                    (const struct netlink_listener *)link;
                if (other != entry && other->port == port) {
                    taken = true;
                    break;
                }
            }
            if (!taken)
                break;
            if (++port == 0)
                port = 1;
        }
        entry->port = port;
    }
    ulock_unlock(&netlink_pool.lock);
    if (entry == NULL)
        return AETHER_LIMIT;
    struct posix_pipe_end *reading = NULL;
    struct posix_pipe_end *writing = NULL;
    int result = posix_pipe_simplex_pair(&reading, &writing);
    if (result != AETHER_OK) {
        /* A ring that was not made is a bind that did not happen, so the room
         * goes back rather than being held by a socket with no address. */
        session_pool_release(&netlink_pool, entry);
        return result;
    }
    socket->inbox = reading->reads;
    socket->inbox_end = reading;
    entry->socket = socket;
    entry->source = writing;
    entry->groups = named.groups;
    /* Everything the machine already has, to the socket that just asked for its
     * events. */
    posix_uevent_replay(socket);
    return AETHER_OK;
}

/* The address this socket answers to. */
static int netlink_address(const struct posix_socket *socket, bool peer,
                           void *address, size_t capacity, size_t *length,
                           bool *structured) {
    *structured = true;
    *length = sizeof(struct posix_netlink_address);
    if (capacity < sizeof(struct posix_netlink_address))
        return AETHER_LIMIT;
    if (peer)
        return AETHER_POSIX_NOT_CONNECTED;
    const struct netlink_listener *entry = netlink_listener_of(socket);
    struct posix_netlink_address named = {
        .family = AF_NETLINK,
        .padding = 0,
        .port = entry != NULL ? entry->port : 0,
        .groups = entry != NULL ? entry->groups : 0};
    session_pool_put(&netlink_pool, entry);
    memcpy(address, &named, sizeof(named));
    return AETHER_OK;
}

/* Let go of the place events were arriving in. */
static void netlink_close(struct posix_socket *socket) {
    ulock_lock(&netlink_pool.lock);
    ufree(socket->filter);
    socket->filter = NULL;
    socket->filter_count = 0;
    ulock_unlock(&netlink_pool.lock);
    struct netlink_listener *entry = netlink_listener_of(socket);
    if (entry == NULL)
        return;
    if (entry->source != NULL)
        posix_pipe_close(entry->source);
    /* The room goes back to the pool, which clears it; a second close of the
     * same socket finds nothing, because a released listener is off the list
     * this looked it up on. */
    session_pool_release(&netlink_pool, entry);
    session_pool_put(&netlink_pool, entry);
}

/* One record, for every socket that asked for the group it belongs to -- and
 * for one socket alone when `only` names it. */
static bool netlink_filter_read(const void *record, size_t offset, void *bytes,
                                size_t length) {
    memcpy(bytes, (const uint8_t *)record + offset, length);
    return true;
}

/* Called with netlink_pool.lock held, which also protects filter replacement.
 */
static size_t netlink_filter_length(const struct posix_socket *socket,
                                    const void *record, size_t length) {
    uint32_t accepted = ubpf_run(socket->filter, socket->filter_count, length,
                                 record, netlink_filter_read);
    return accepted < length ? accepted : length;
}

size_t posix_netlink_uevent(const void *record, size_t length,
                            struct posix_socket *only, uint32_t groups) {
    size_t taken = 0;
    ulock_lock(&netlink_pool.lock);
    for (struct session_link *link = netlink_pool.live; link != NULL;
         link = link->next) {
        struct netlink_listener *listener = (struct netlink_listener *)link;
        if (only != NULL && listener->socket != only)
            continue;
        if ((listener->groups & groups) == 0)
            continue;
        size_t accepted =
            netlink_filter_length(listener->socket, record, length);
        if (accepted == 0)
            continue;
        /* A full ring drops the record for this listener and the walk goes on,
         * because one program that is not reading is not a reason to stop
         * telling the others. */
        const struct posix_message_source source = {.groups = groups};
        if (posix_pipe_inject_message(listener->source, record, accepted,
                                      &source))
            ++taken;
    }
    ulock_unlock(&netlink_pool.lock);
    return taken;
}

/* udev sends processed events to group 2 and hands queued events to a worker by
 * port. */
static int netlink_send(struct posix_socket *socket,
                        struct posix_process *process,
                        const struct posix_netlink_address *destination,
                        const void *record, size_t length) {
    const struct netlink_listener *sender = netlink_listener_of(socket);
    if (sender == NULL) {
        const struct posix_netlink_address local = {.family = AF_NETLINK};
        int result = netlink_bind(socket, process, &local, sizeof(local));
        if (result != AETHER_OK)
            return result;
        sender = netlink_listener_of(socket);
        if (sender == NULL)
            return AETHER_INVALID;
    }
    const struct posix_message_source source = {
        .port = sender->port,
        .groups = destination->port != 0 ? 0 : destination->groups,
        .pid = process->pid,
        .uid = process->uid,
        .gid = process->gid};
    session_pool_put(&netlink_pool, sender);
    size_t taken = 0;
    ulock_lock(&netlink_pool.lock);
    for (struct session_link *link = netlink_pool.live; link != NULL;
         link = link->next) {
        struct netlink_listener *listener = (struct netlink_listener *)link;
        if (destination->port != 0
                ? listener->port != destination->port
                : (listener->groups & destination->groups) == 0)
            continue;
        size_t accepted =
            netlink_filter_length(listener->socket, record, length);
        if (accepted == 0) {
            ++taken; /* Filtering discards reception, not the sender's send. */
            continue;
        }
        if (posix_pipe_inject_message(listener->source, record, accepted,
                                      &source))
            ++taken;
    }
    ulock_unlock(&netlink_pool.lock);
    if (taken == 0)
        return AETHER_POSIX_CONNECTION_REFUSED;
    return AETHER_OK;
}

/* The options of this family, and the level they are asked at. */
#define SOL_NETLINK 270U
#define NETLINK_ADD_MEMBERSHIP 1U
#define NETLINK_DROP_MEMBERSHIP 2U
#define NETLINK_LIST_MEMBERSHIPS 9U

/* How many groups this family has: the kernel's own events, and the ones udev
 * has finished with. */
#define NETLINK_GROUP_MAX 2U

/* What a program watching devices asks of its socket that is not a question
 * about being a socket at all. */
static int netlink_setsockopt(struct posix_socket *socket, uint32_t level,
                              uint32_t option, const void *value,
                              size_t length) {
    if (level != SOL_NETLINK) {
        if (level == SOL_SOCKET &&
            (option == SO_ATTACH_FILTER || option == SO_DETACH_FILTER)) {
            struct ubpf_instruction *owned = NULL;
            if (option == SO_ATTACH_FILTER) {
                if (!ubpf_validate(value, length))
                    return AETHER_INVALID;
                owned = umalloc(length);
                if (owned == NULL)
                    return AETHER_NO_MEMORY;
                memcpy(owned, value, length);
            }
            ulock_lock(&netlink_pool.lock);
            if (option == SO_DETACH_FILTER && socket->filter == NULL) {
                ulock_unlock(&netlink_pool.lock);
                return AETHER_NOT_FOUND;
            }
            ufree(socket->filter);
            socket->filter = owned;
            socket->filter_count = owned != NULL ? length / sizeof(*owned) : 0;
            ulock_unlock(&netlink_pool.lock);
            return AETHER_OK;
        }
        return socket_setsockopt(socket, level, option, value, length);
    }
    if (option != NETLINK_ADD_MEMBERSHIP && option != NETLINK_DROP_MEMBERSHIP)
        return AETHER_NOT_SUPPORTED;
    int32_t group;
    if (length != sizeof(group))
        return AETHER_INVALID;
    memcpy(&group, value, sizeof(group));
    if (group < 1 || (uint32_t)group > NETLINK_GROUP_MAX)
        return AETHER_INVALID;
    /* The search and the write are one critical section, because the write is
     * deciding what this socket is told about: a delivery walk that ran between
     * them would be reading a membership that is half changed. */
    ulock_lock(&netlink_pool.lock);
    struct netlink_listener *entry = netlink_listener_of_locked(socket);
    if (entry == NULL) {
        ulock_unlock(&netlink_pool.lock);
        return AETHER_INVALID;
    }
    uint32_t bit = (uint32_t)1 << (group - 1);
    if (option == NETLINK_ADD_MEMBERSHIP)
        entry->groups |= bit;
    else
        entry->groups &= ~bit;
    ulock_unlock(&netlink_pool.lock);
    return AETHER_OK;
}

/* The other direction of the same question: which groups this socket is in. */
static int netlink_getsockopt(struct posix_socket *socket, uint32_t level,
                              uint32_t option, void *value, size_t capacity,
                              size_t *length) {
    if (level != SOL_NETLINK)
        return socket_getsockopt(socket, level, option, value, capacity,
                                 length);
    if (option != NETLINK_LIST_MEMBERSHIPS)
        return AETHER_NOT_SUPPORTED;
    const struct netlink_listener *entry = netlink_listener_of(socket);
    uint32_t groups = entry != NULL ? entry->groups : 0;
    session_pool_put(&netlink_pool, entry);
    if (capacity < sizeof(groups))
        return AETHER_INVALID;
    memcpy(value, &groups, sizeof(groups));
    *length = sizeof(groups);
    return AETHER_OK;
}

/* A socket of the family whose addresses are not names. */
static const struct posix_socket_ops netlink_ops = {
    .name = "netlink",
    .bind_address = netlink_bind,
    .setsockopt = netlink_setsockopt,
    .getsockopt = netlink_getsockopt,
    .address = netlink_address,
    .close = netlink_close};

static const struct posix_socket_ops inet_ops = {
    .name = "inet",
    .bind_address = posix_inet_bind,
    .listen = posix_inet_listen,
    .connect_address = posix_inet_connect,
    .accept = posix_inet_accept,
    .setsockopt = posix_inet_setsockopt,
    .getsockopt = posix_inet_getsockopt,
    .address = posix_inet_address,
    .pending = posix_inet_pending,
    .close = posix_inet_close};

const struct posix_socket_ops *
posix_socket_ops_for(uint32_t domain, uint32_t type, uint32_t protocol) {
    /* A protocol of zero is the one the family itself carries; there is no
     * second one over a Unix socket of either kind, so anything else names a
     * protocol this system does not have rather than one it has not been asked
     * for yet. */
    if (domain == AF_UNIX && protocol == 0) {
        if (type == POSIX_SOCKET_STREAM || type == POSIX_SOCKET_SEQPACKET)
            return &unix_ops;
        if (type == POSIX_SOCKET_DGRAM)
            return &unix_dgram_ops;
    }
    /* The family whose addresses are not names. */
    if (domain == AF_NETLINK &&
        (type == POSIX_SOCKET_RAW || type == POSIX_SOCKET_DGRAM) &&
        protocol == NETLINK_KOBJECT_UEVENT)
        return &netlink_ops;
    if (domain == AF_NETLINK &&
        (type == POSIX_SOCKET_RAW || type == POSIX_SOCKET_DGRAM) &&
        (protocol == NETLINK_ROUTE || protocol == NETLINK_GENERIC))
        return &inet_ops;
    if (domain == AF_PACKET &&
        (type == POSIX_SOCKET_RAW || type == POSIX_SOCKET_DGRAM))
        return &inet_ops;
    /* Internet protocol sockets - TCP and UDP */
    if (domain == AF_INET || domain == AF_INET6) {
        if (type == POSIX_SOCKET_STREAM &&
            (protocol == 0 || protocol == IPPROTO_TCP))
            return &inet_ops;
        if (type == POSIX_SOCKET_DGRAM &&
            (protocol == 0 || protocol == IPPROTO_UDP ||
             (domain == AF_INET && protocol == IPPROTO_ICMP) ||
             (domain == AF_INET6 && protocol == IPPROTO_ICMPV6)))
            return &inet_ops;
    }
    return NULL;
}

static struct posix_peer_credentials
peer_credentials(const struct posix_process *process) {
    struct posix_owner owner = posix_credential_owner(process);
    return (struct posix_peer_credentials){
        .pid = (int32_t)process->pid, .uid = owner.uid, .gid = owner.gid};
}

int posix_socket_init(struct posix_socket *socket, uint32_t domain,
                      uint32_t type, uint32_t protocol,
                      const struct posix_process *peer) {
    const struct posix_socket_ops *ops =
        posix_socket_ops_for(domain, type, protocol);
    if (ops == NULL)
        return AETHER_NOT_SUPPORTED;
    *socket = (struct posix_socket){.ops = ops,
                                    .domain = domain,
                                    .type = type,
                                    .protocol = protocol,
                                    .send_buffer = SOCKET_BUFFER,
                                    .receive_buffer = SOCKET_BUFFER};
    if (peer != NULL)
        socket->peer = peer_credentials(peer);
    return AETHER_OK;
}

void posix_socket_close(struct posix_socket *socket) {
    if (socket->ops != NULL && socket->ops->close != NULL)
        socket->ops->close(socket);
    *socket = (struct posix_socket){0};
}

struct posix_socket *posix_socket_alloc(const struct posix_socket *shape) {
    struct posix_socket *socket = umalloc(sizeof(*socket));
    if (socket != NULL)
        *socket = *shape;
    return socket;
}

void posix_socket_free(struct posix_socket *socket) {
    posix_socket_close(socket);
    ufree(socket);
}

int posix_socket_setsockopt(struct posix_socket *socket, uint32_t level,
                            uint32_t option, const void *value, size_t length) {
    if (socket->ops == NULL || socket->ops->setsockopt == NULL)
        return AETHER_NOT_SUPPORTED;
    return socket->ops->setsockopt(socket, level, option, value, length);
}

static int description_getsockopt(const struct posix_description *description,
                                  uint32_t level, uint32_t option, void *value,
                                  size_t capacity, size_t *length) {
    if (level == SOL_SOCKET && option == SO_COOKIE) {
        /* Aliases share the description, and each socket has its own. */
        if (capacity < sizeof(description->identifier))
            return AETHER_INVALID;
        memcpy(value, &description->identifier,
               sizeof(description->identifier));
        *length = sizeof(description->identifier);
        return AETHER_OK;
    }
    struct posix_socket *socket = description->socket;
    if (socket->ops == NULL || socket->ops->getsockopt == NULL)
        return AETHER_NOT_SUPPORTED;
    return socket->ops->getsockopt(socket, level, option, value, capacity,
                                   length);
}

/* The value of an option that is a yes or a no, which is an int in POSIX and
 * nothing else in practice. */
static int set_flag(struct posix_socket *socket, const void *value,
                    size_t length, uint32_t flag) {
    if (length != sizeof(int32_t))
        return AETHER_INVALID;
    int32_t enabled;
    memcpy(&enabled, value, sizeof(enabled));
    if (enabled != 0)
        socket->options |= flag;
    else
        socket->options &= ~flag;
    if (socket->listener != NULL) {
        ulock_lock(&listener_pool.lock);
        struct unix_listener *listener = socket->listener;
        listener->options = socket->options;
        for (unsigned int index = 0; index < listener->count; ++index)
            posix_pipe_socket_options(
                listener->waiting[(listener->head + index) % UNIX_BACKLOG_LIMIT]
                    .end,
                socket->options);
        ulock_unlock(&listener_pool.lock);
    }
    return AETHER_OK;
}

static int get_flag(const struct posix_socket *socket, uint32_t flag,
                    void *value, size_t capacity, size_t *length) {
    if (capacity < sizeof(int32_t))
        return AETHER_INVALID;
    int32_t enabled = (socket->options & flag) != 0;
    memcpy(value, &enabled, sizeof(enabled));
    *length = sizeof(enabled);
    return AETHER_OK;
}

/* A size a caller asked a buffer to be. */
static int check_size(const void *value, size_t length) {
    if (length != sizeof(int32_t))
        return AETHER_INVALID;
    int32_t number;
    memcpy(&number, value, sizeof(number));
    return number < 0 ? AETHER_INVALID : AETHER_OK;
}

static int get_number(int64_t number, void *value, size_t capacity,
                      size_t *length) {
    if (capacity < sizeof(int32_t) || number < INT32_MIN || number > INT32_MAX)
        return AETHER_INVALID;
    int32_t narrowed = (int32_t)number;
    memcpy(value, &narrowed, sizeof(narrowed));
    *length = sizeof(narrowed);
    return AETHER_OK;
}

static int socket_setsockopt(struct posix_socket *socket, uint32_t level,
                             uint32_t option, const void *value,
                             size_t length) {
    if (level != SOL_SOCKET)
        return AETHER_POSIX_NO_OPTION;
    switch (option) {
    case SO_REUSEADDR:
        return set_flag(socket, value, length, POSIX_SOCKET_REUSEADDR);
    case SO_KEEPALIVE:
        return set_flag(socket, value, length, POSIX_SOCKET_KEEPALIVE);
    case SO_PASSCRED:
        return set_flag(socket, value, length, POSIX_SOCKET_PASSCRED);
    /* Asking to be told when each message arrived. */
    case SO_TIMESTAMP:
    case SO_TIMESTAMPNS:
        return set_flag(socket, value, length, POSIX_SOCKET_TIMESTAMP);
    case SO_LINGER:
        /* A struct linger is two ints, and a stream over a ring closes without
         * waiting, so what is kept is that a caller asked -- not a delay, which
         * is the one thing this cannot do. */
        if (length != 2 * sizeof(int32_t))
            return AETHER_INVALID;
        int32_t linger[2];
        memcpy(linger, value, sizeof(linger));
        if (linger[0] != 0) {
            if (linger[1] != 0)
                return AETHER_NOT_SUPPORTED;
            socket->options |= POSIX_SOCKET_LINGER;
        } else {
            socket->options &= ~POSIX_SOCKET_LINGER;
        }
        return AETHER_OK;
    case SO_SNDBUF:
    case SO_RCVBUF:
    /* The two "force" spellings ask for the same buffer while saying not to
     * hold the request to the system's limit on it. */
    case SO_SNDBUFFORCE:
    case SO_RCVBUFFORCE:
        return check_size(value, length);
    default:
        return AETHER_POSIX_NO_OPTION;
    }
}

static int socket_getsockopt(struct posix_socket *socket, uint32_t level,
                             uint32_t option, void *value, size_t capacity,
                             size_t *length) {
    if (level != SOL_SOCKET)
        return AETHER_POSIX_NO_OPTION;
    switch (option) {
    case SO_TYPE:
        return get_number(socket->type, value, capacity, length);
    case SO_DOMAIN:
        return get_number(socket->domain, value, capacity, length);
    case SO_PROTOCOL:
        return get_number(socket->protocol, value, capacity, length);
    case SO_ERROR:
        /* Nothing is ever queued here: a stream reports a failure to the call
         * that met it, and there is no second place for one to wait. */
        return get_number(0, value, capacity, length);
    case SO_ACCEPTCONN:
        return get_number(socket->listener != NULL &&
                              socket->listener->listening,
                          value, capacity, length);
    case SO_SNDBUF:
        return get_number((int64_t)socket->send_buffer, value, capacity,
                          length);
    case SO_RCVBUF:
        return get_number((int64_t)socket->receive_buffer, value, capacity,
                          length);
    case SO_REUSEADDR:
        return get_flag(socket, POSIX_SOCKET_REUSEADDR, value, capacity,
                        length);
    case SO_KEEPALIVE:
        return get_flag(socket, POSIX_SOCKET_KEEPALIVE, value, capacity,
                        length);
    case SO_PASSCRED:
        return get_flag(socket, POSIX_SOCKET_PASSCRED, value, capacity, length);
    case SO_TIMESTAMP:
    case SO_TIMESTAMPNS:
        return get_flag(socket, POSIX_SOCKET_TIMESTAMP, value, capacity,
                        length);
    case SO_LINGER: {
        if (capacity < 2 * sizeof(int32_t))
            return AETHER_INVALID;
        int32_t linger[2] = {(socket->options & POSIX_SOCKET_LINGER) != 0, 0};
        memcpy(value, linger, sizeof(linger));
        *length = sizeof(linger);
        return AETHER_OK;
    }
    case SO_PEERCRED: {
        if (socket->peer.pid == 0)
            return AETHER_POSIX_NOT_CONNECTED;
        if (capacity < sizeof(socket->peer))
            return AETHER_INVALID;
        memcpy(value, &socket->peer, sizeof(socket->peer));
        *length = sizeof(socket->peer);
        return AETHER_OK;
    }
    default:
        return AETHER_POSIX_NO_OPTION;
    }
}

/* The number a socket reports as its inode, which is made here rather than
 * taken from a filesystem: a socket that has not been bound has no entry to be
 * numbered by, and a socket that has been bound is still the same socket -- the
 * number a descriptor was opened with does not change when the socket is given
 * a name. */
#define SOCKET_TAG (UINT64_C(1) << 62)
static uint64_t next_socket_inode = 1;

static uint64_t socket_inode(void) {
    if (next_socket_inode >= (UINT64_C(1) << 47))
        return 0;
    return SOCKET_TAG | next_socket_inode++;
}

/* The descriptor a request names, when what the request is about is the socket
 * on it. */
static struct posix_description *
socket_description(struct posix_process *process, uint64_t descriptor) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return NULL;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return NULL;
    return description;
}

static int unix_bind(struct posix_socket *socket, struct posix_process *process,
                     const char *path) {
    if (socket->listener != NULL)
        return AETHER_INVALID;
    size_t length = strlen(path);
    if (length == 0 || length >= UNIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    /* A name that is already there is a name that is taken, whatever is at it:
     * the point of a name is that exactly one socket answers to it, and a
     * second socket bound to the same path would make which one a connector
     * reaches a matter of luck. */
    struct aether_archive_entry entry;
    int result = posix_vfs_lookup(path, &entry);
    if (result == AETHER_OK)
        return AETHER_POSIX_ADDRESS_IN_USE;
    if (result != AETHER_NOT_FOUND)
        return result;
    struct unix_listener *listener = listener_claim();
    if (listener == NULL)
        return AETHER_LIMIT;
    result = posix_vfs_create(path, 0140000U | (0777U & ~posix_umask(process)),
                              posix_credential_owner(process), &entry);
    if (result != AETHER_OK) {
        /* A name that was not made is a listener that is not there, so the room
         * goes back rather than being held by a socket with no name. */
        session_pool_release(&listener_pool, listener);
        return result;
    }
    listener->node = entry.identifier;
    socket->listener = listener;
    return AETHER_OK;
}

/* The name a socket takes when it gives itself one, which is what a caller that
 * passed an empty name is asking for. */
static size_t name_number(char *name, size_t used, size_t room,
                          uint64_t value) {
    char back[24];
    size_t count = 0;
    do {
        back[count++] = (char)('0' + (char)(value % 10));
        value /= 10;
    } while (value != 0);
    for (size_t index = 0; index < count && used + 1 < room; ++index)
        name[used++] = back[count - 1 - index];
    return used;
}

static size_t held_autobind(uint32_t owner, char *name, size_t room) {
    static uint64_t counter;
    ++counter;
    /* Two numbers and a separator, written a digit at a time rather than
     * through the C library's formatting, which this side of the boundary does
     * not have. */
    size_t used = 0;
    name[used++] = 'a';
    used = name_number(name, used, room, owner);
    if (used + 1 < room)
        name[used++] = '-';
    return name_number(name, used, room, counter);
}

/* Binding a socket to a name the family keeps rather than one a directory
 * holds. */
static int unix_bind_address(struct posix_socket *socket,
                             struct posix_process *process, const void *address,
                             size_t length) {
    struct posix_unix_address named;
    if (length < POSIX_UNIX_PATH_AT + 1 ||
        length > POSIX_UNIX_PATH_AT + POSIX_UNIX_PATH_ROOM)
        return AETHER_INVALID;
    memcpy(&named, address, length < sizeof(named) ? length : sizeof(named));
    if (named.family != AF_UNIX)
        return AETHER_POSIX_NOT_SUPPORTED;
    if (named.path[0] != 0)
        return AETHER_INVALID;
    if (socket->listener != NULL)
        return AETHER_INVALID;
    size_t name_length = length - POSIX_UNIX_PATH_AT - 1;
    char name[UNIX_PATH_MAX];
    if (name_length >= sizeof(name))
        return AETHER_POSIX_NAME_TOO_LONG;
    if (name_length == 0)
        name_length = held_autobind(process->pid, name, sizeof(name));
    else
        memcpy(name, named.path + 1, name_length);
    /* A name that is already held is a name that is taken, by the same rule a
     * path follows: exactly one socket answers to a name, and a second one
     * answering to it would make which a connector reaches a matter of luck. */
    struct unix_listener *taken = listener_find_held(name, name_length);
    if (taken != NULL) {
        session_pool_put(&listener_pool, taken);
        return AETHER_POSIX_ADDRESS_IN_USE;
    }
    struct unix_listener *listener = listener_claim();
    if (listener == NULL)
        return AETHER_LIMIT;
    listener->held = true;
    listener->name_length = name_length;
    memcpy(listener->bound_name, name, name_length);
    socket->listener = listener;
    return AETHER_OK;
}

/* Connecting to a name the family keeps. */
static int unix_connect_address(struct posix_socket *socket,
                                const void *address, size_t length,
                                struct posix_process *process,
                                uint32_t descriptor) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL || description->socket != socket)
        return AETHER_BAD_HANDLE;
    /* The same refusal the other door makes, for the same reason -- see
     * `unix_connect` for both and for why being named is not one of them. */
    if (description->pipe != NULL ||
        (socket->listener != NULL && socket->listener->listening))
        return AETHER_POSIX_ALREADY_CONNECTED;
    struct posix_unix_address named;
    if (length < POSIX_UNIX_PATH_AT + 1 ||
        length > POSIX_UNIX_PATH_AT + POSIX_UNIX_PATH_ROOM)
        return AETHER_INVALID;
    memcpy(&named, address, length < sizeof(named) ? length : sizeof(named));
    if (named.family != AF_UNIX)
        return AETHER_POSIX_NOT_SUPPORTED;
    /* A path is not reachable from here: it has to be resolved, and that is the
     * other door's work. */
    if (named.path[0] != 0)
        return AETHER_INVALID;
    size_t name_length = length - POSIX_UNIX_PATH_AT - 1;
    /* An address with no name at all reaches nothing: the family has no name to
     * look up, and a connector that passed one has asked to connect to whatever
     * happens to answer, which is not a question a name can be. */
    if (name_length == 0)
        return AETHER_POSIX_CONNECTION_REFUSED;
    struct unix_listener *listener =
        listener_find_held(named.path + 1, name_length);
    if (listener == NULL)
        return AETHER_POSIX_CONNECTION_REFUSED;
    int result = unix_pair(listener, 0, process, descriptor);
    session_pool_put(&listener_pool, listener);
    return result;
}

/* The ring a bound datagram socket receives messages in, made and put on both
 * sides: the reading end is what the binding socket keeps -- it is where the
 * messages addressed to the name arrive -- and the writing end is kept by the
 * name, because the name is what a sender resolves and this is the end it puts
 * a message through. */
static int unix_dgram_receive(struct posix_socket *socket,
                              struct unix_listener *listener) {
    struct posix_pipe_end *reading = NULL;
    struct posix_pipe_end *writing = NULL;
    int result = posix_pipe_simplex_pair(&reading, &writing);
    if (result != AETHER_OK)
        return result;
    listener->inbox = writing;
    socket->listener = listener;
    socket->inbox = reading->reads;
    socket->inbox_end = reading;
    return AETHER_OK;
}

/* A ring given back by a bind that could not finish: both ends of it, and the
 * room the name was to have been kept in. */
static void unix_dgram_unreceive(struct posix_socket *socket,
                                 struct unix_listener *listener) {
    struct posix_pipe_end *writing = listener->inbox;
    struct posix_pipe_end *reading = socket->inbox_end;
    listener->inbox = NULL;
    socket->listener = NULL;
    socket->inbox = NULL;
    socket->inbox_end = NULL;
    if (reading != NULL)
        posix_pipe_close(reading);
    if (writing != NULL)
        posix_pipe_close(writing);
    session_pool_release(&listener_pool, listener);
}

/* A datagram socket's name, and the ring the messages addressed to it arrive
 * in. */
static int unix_dgram_bind(struct posix_socket *socket,
                           struct posix_process *process, const char *path) {
    if (socket->listener != NULL || socket->inbox != NULL)
        return AETHER_INVALID;
    size_t length = strlen(path);
    if (length == 0 || length >= UNIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    struct aether_archive_entry entry;
    int result = posix_vfs_lookup(path, &entry);
    if (result == AETHER_OK)
        return AETHER_POSIX_ADDRESS_IN_USE;
    if (result != AETHER_NOT_FOUND)
        return result;
    struct unix_listener *listener = listener_claim();
    if (listener == NULL)
        return AETHER_LIMIT;
    result = unix_dgram_receive(socket, listener);
    if (result != AETHER_OK) {
        session_pool_release(&listener_pool, listener);
        return result;
    }
    result = posix_vfs_create(path, 0140000U | (0777U & ~posix_umask(process)),
                              posix_credential_owner(process), &entry);
    if (result != AETHER_OK) {
        unix_dgram_unreceive(socket, listener);
        return result;
    }
    listener->node = entry.identifier;
    return AETHER_OK;
}

/* The same bind for a name the family keeps rather than one a directory holds.
 */
static int unix_dgram_bind_address(struct posix_socket *socket,
                                   struct posix_process *process,
                                   const void *address, size_t length) {
    struct posix_unix_address named;
    if (length < POSIX_UNIX_PATH_AT + 1 ||
        length > POSIX_UNIX_PATH_AT + POSIX_UNIX_PATH_ROOM)
        return AETHER_INVALID;
    memcpy(&named, address, length < sizeof(named) ? length : sizeof(named));
    if (named.family != AF_UNIX)
        return AETHER_POSIX_NOT_SUPPORTED;
    if (named.path[0] != 0)
        return AETHER_INVALID;
    if (socket->listener != NULL || socket->inbox != NULL)
        return AETHER_INVALID;
    size_t name_length = length - POSIX_UNIX_PATH_AT - 1;
    char name[UNIX_PATH_MAX];
    if (name_length >= sizeof(name))
        return AETHER_POSIX_NAME_TOO_LONG;
    if (name_length == 0)
        name_length = held_autobind(process->pid, name, sizeof(name));
    else
        memcpy(name, named.path + 1, name_length);
    struct unix_listener *taken = listener_find_held(name, name_length);
    if (taken != NULL) {
        session_pool_put(&listener_pool, taken);
        return AETHER_POSIX_ADDRESS_IN_USE;
    }
    struct unix_listener *listener = listener_claim();
    if (listener == NULL)
        return AETHER_LIMIT;
    listener->held = true;
    listener->name_length = name_length;
    memcpy(listener->bound_name, name, name_length);
    return unix_dgram_receive(socket, listener);
}

/* A datagram socket that has been given somewhere to send. */
static int unix_dgram_connect(struct posix_socket *socket, const char *path,
                              const struct posix_description *target,
                              struct posix_process *process,
                              uint32_t descriptor) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL || description->socket != socket)
        return AETHER_BAD_HANDLE;
    /* A socket that already sends somewhere, or that is connected to a stream,
     * is not one that can be given a second place to send to: a connection is
     * made once, and asking again would be asking for one to be replaced. */
    if (description->pipe != NULL || socket->destination != NULL)
        return AETHER_POSIX_ALREADY_CONNECTED;
    if (target != NULL)
        return AETHER_NOT_SUPPORTED;
    size_t length = strlen(path);
    if (length == 0 || length >= UNIX_PATH_MAX)
        return AETHER_POSIX_NAME_TOO_LONG;
    struct posix_pipe *ring = NULL;
    int result = unix_inbox(process, path, &ring);
    if (result != AETHER_OK)
        return result == AETHER_NOT_FOUND ? AETHER_POSIX_CONNECTION_REFUSED
                                          : result;
    char *copied = umalloc(length + 1);
    if (copied == NULL)
        return AETHER_LIMIT;
    memcpy(copied, path, length + 1);
    socket->destination = copied;
    return AETHER_OK;
}

static int unix_listen(struct posix_socket *socket, uint32_t backlog,
                       const struct posix_process *process) {
    /* A socket with no name has nothing to listen on. */
    if (socket->listener == NULL)
        return AETHER_INVALID;
    if (backlog == 0)
        backlog = 1;
    if (backlog > UNIX_BACKLOG_LIMIT)
        backlog = UNIX_BACKLOG_LIMIT;
    ulock_lock(&listener_pool.lock);
    if (!socket->listener->listening)
        socket->listener->credentials = peer_credentials(process);
    socket->listener->listening = true;
    socket->listener->backlog = backlog;
    socket->listener->options = socket->options;
    ulock_unlock(&listener_pool.lock);
    return AETHER_OK;
}

bool posix_socket_connect_ready(const struct posix_request *request) {
    struct unix_listener *listener = request->connect_listener;
    ulock_lock(&listener_pool.lock);
    bool ready = !listener->listening ||
                 (request->connect_node != 0 &&
                  request->connect_node != listener->node) ||
                 listener->count < listener->backlog;
    ulock_unlock(&listener_pool.lock);
    return ready;
}

void posix_socket_connect_release(struct posix_request *request) {
    if (request->connect_listener == NULL)
        return;
    session_pool_put(&listener_pool, request->connect_listener);
    request->connect_listener = NULL;
    request->connect_node = 0;
}

/* Called with the listener lock, both before allocation and before enqueue. */
static int unix_connect_room(struct unix_listener *listener, uint64_t node,
                             struct posix_process *process,
                             uint32_t descriptor) {
    if (!listener->listening || (node != 0 && node != listener->node))
        return AETHER_POSIX_CONNECTION_REFUSED;
    if (listener->count < listener->backlog)
        return AETHER_OK;
    if ((process->descriptors[descriptor].description->status &
         AETHER_POSIX_NONBLOCK) != 0 ||
        process->request == NULL)
        return AETHER_POSIX_WOULD_BLOCK;
    session_pool_hold_locked(&listener_pool, listener);
    process->request->connect_listener = listener;
    process->request->connect_node = node;
    return AETHER_BUSY;
}

/* The two ends of one connection, made and handed over. */
static int unix_pair(struct unix_listener *listener, uint64_t node,
                     struct posix_process *process, uint32_t descriptor) {
    ulock_lock(&listener_pool.lock);
    int result = unix_connect_room(listener, node, process, descriptor);
    ulock_unlock(&listener_pool.lock);
    if (result != AETHER_OK)
        return result;
    struct posix_pipe_end *near = NULL;
    struct posix_pipe_end *far = NULL;
    result = posix_pipe_pair(&near, &far);
    if (result != AETHER_OK)
        return result;
    /* Publish the pending connection only after both endpoints are ready. */
    ulock_lock(&listener_pool.lock);
    result = unix_connect_room(listener, node, process, descriptor);
    if (result == AETHER_OK)
        result = posix_connect_description(process, descriptor, near,
                                           listener->credentials);
    if (result == AETHER_OK) {
        posix_pipe_socket_options(far, listener->options);
        unsigned int slot =
            (listener->head + listener->count) % UNIX_BACKLOG_LIMIT;
        listener->waiting[slot] = (struct unix_pending){
            .end = far, .peer = peer_credentials(process)};
        ++listener->count;
        posix_poll_publish(&listener->poll, AETHER_POSIX_POLL_READABLE);
    }
    ulock_unlock(&listener_pool.lock);
    if (result != AETHER_OK) {
        posix_pipe_close(near);
        posix_pipe_close(far);
    }
    return result;
}

static int unix_connect(struct posix_socket *socket, const char *path,
                        const struct posix_description *target,
                        struct posix_process *process, uint32_t descriptor) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL || description->socket != socket)
        return AETHER_BAD_HANDLE;
    if (description->pipe != NULL ||
        (socket->listener != NULL && socket->listener->listening))
        return AETHER_POSIX_ALREADY_CONNECTED;
    struct aether_archive_entry entry;
    if (target != NULL) {
        entry = target->entry;
        (void)posix_nodes_refresh(entry.identifier, &entry);
    } else {
        int result = posix_vfs_lookup(path, &entry);
        if (result != AETHER_OK)
            return result == AETHER_NOT_FOUND ? AETHER_POSIX_CONNECTION_REFUSED
                                              : result;
    }
    /* A name that is there and is not a socket, or is a socket nobody is
     * listening on, is a name nothing answers to. */
    if ((entry.mode & 0170000U) != 0140000U)
        return AETHER_POSIX_CONNECTION_REFUSED;
    if (!posix_credential_access(process, &entry, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    struct unix_listener *listener =
        target != NULL ? target->socket_path : listener_find(entry.identifier);
    if (listener == NULL)
        return AETHER_POSIX_CONNECTION_REFUSED;
    /* A procfs descriptor keeps the original socket reachable after unlink. */
    int result = unix_pair(listener, target == NULL ? entry.identifier : 0,
                           process, descriptor);
    if (target == NULL)
        session_pool_put(&listener_pool, listener);
    return result;
}

static int unix_accept(struct posix_socket *socket,
                       struct posix_process *process, uint32_t status,
                       uint32_t flags, uint32_t *descriptor, uint32_t *peer) {
    struct unix_listener *listener = socket->listener;
    if (listener == NULL || !listener->listening)
        return AETHER_INVALID;
    /* Nothing waiting is not a failure: it is the answer a non-blocking accept
     * is given, and what a blocking one waits for -- the caller in the server
     * parks the request on it, because a program told EAGAIN has no reason to
     * come back and this is where the listener's own flags are read. */
    /* Asking whether there is anything to accept and taking it are one step:
     * two programs accepting on one listener are two turns, and one that read
     * the count and then took the head would take the entry the other one has
     * just taken. */
    ulock_lock(&listener_pool.lock);
    if (listener->count == 0) {
        ulock_unlock(&listener_pool.lock);
        return AETHER_BUSY;
    }
    struct unix_pending pending = listener->waiting[listener->head];
    listener->waiting[listener->head] = (struct unix_pending){0};
    listener->head = (listener->head + 1) % UNIX_BACKLOG_LIMIT;
    --listener->count;
    posix_poll_publish(&listener->poll,
                       listener->count ? AETHER_POSIX_POLL_READABLE : 0);
    ulock_unlock(&listener_pool.lock);
    /* What is accepted is a socket of the same kind as the one that accepted it
     * -- the same family, type and protocol -- with the process that connected
     * as its peer. */
    struct posix_socket shape = *socket;
    shape.listener = NULL;
    shape.peer = pending.peer;
    int result = posix_install_pipe(
        process, pending.end, posix_pipe_inode(pending.end), 0140600U,
        status | AETHER_POSIX_READ | AETHER_POSIX_WRITE, flags, &shape);
    if (result < 0) {
        posix_pipe_close(pending.end);
        return result;
    }
    *descriptor = (uint32_t)result;
    *peer = (uint32_t)pending.peer.pid;
    return AETHER_OK;
}

static int unix_address(const struct posix_socket *socket, bool peer,
                        void *address, size_t capacity, size_t *length,
                        bool *structured) {
    /* A name this family keeps is written as the address it arrived in, with
     * the null that marks it as one of those at the front: what a program is
     * told is what it would have to pass to connect here, and for this kind of
     * name that is the address rather than the string inside it. */
    if (!peer && socket->listener != NULL && socket->listener->held) {
        size_t held = socket->listener->name_length;
        struct posix_unix_address named;
        memset(&named, 0, sizeof(named));
        named.family = AF_UNIX;
        memcpy(named.path + 1, socket->listener->bound_name, held);
        size_t whole = POSIX_UNIX_PATH_AT + 1 + held;
        size_t copied = whole < capacity ? whole : capacity;
        memcpy(address, &named, copied);
        *structured = true;
        *length = copied;
        return AETHER_OK;
    }
    *structured = false;
    char *path = address;
    /* The other end of a connection is not named here: a program that connects
     * to a name has no name of its own unless it binds one, and what is known
     * about it is what SO_PEERCRED is for. */
    if (peer || socket->listener == NULL || socket->listener->node == 0) {
        *length = 0;
        return AETHER_OK;
    }
    char name[AETHER_POSIX_PATH_MAX];
    int result = node_path(socket->listener->node, name, sizeof(name));
    if (result != AETHER_OK)
        return result;
    /* A name longer than the room the caller offered is cut to fit rather than
     * refused, and the answer says how much of it there is: the room is the
     * caller's to choose, and one that allowed less than the whole name is told
     * what it got rather than left with nothing. */
    size_t used = strlen(name);
    if (used > capacity)
        used = capacity;
    memcpy(path, name, used);
    *length = used;
    return AETHER_OK;
}

size_t posix_socket_unix_source(const struct posix_socket *socket,
                                struct posix_unix_address *address) {
    if (!socket || socket->ops != &unix_dgram_ops || !socket->listener)
        return 0;
    const struct unix_listener *listener = socket->listener;
    size_t prefix = listener->held ? 1U : 0U;
    if (listener->name_length > sizeof(address->path) - prefix)
        return 0;
    address->family = AF_UNIX;
    address->path[0] = 0;
    memcpy(address->path + prefix, listener->bound_name, listener->name_length);
    size_t length = prefix + listener->name_length;
    if (!listener->held && length < sizeof(address->path))
        address->path[length++] = 0;
    return POSIX_UNIX_PATH_AT + length;
}

static bool unix_pending(const struct posix_socket *socket) {
    return socket->listener != NULL && socket->listener->listening &&
           socket->listener->count != 0;
}

static void unix_close(struct posix_socket *socket) {
    /* The ring the messages arrive in is let go of here, and it is let go of
     * last: releasing the listener closes the end senders put messages through,
     * and this closes the end the socket was keeping the ring alive with, which
     * is when the ring itself is collected. */
    listener_release(socket->listener);
    socket->listener = NULL;
    if (socket->inbox_end != NULL) {
        posix_pipe_close(socket->inbox_end);
        socket->inbox_end = NULL;
    }
    socket->inbox = NULL;
    /* The name a connected socket sends to is the one thing a socket holds that
     * is not part of it, so it is the one thing that has to be given back. */
    ufree(socket->destination);
    socket->destination = NULL;
}

int posix_socket_create(struct posix_process *process, uint32_t status,
                        uint32_t flags, uint32_t domain, uint32_t type,
                        uint32_t protocol) {
    if ((status & ~AETHER_POSIX_NONBLOCK) != 0 ||
        (flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    if (domain == AF_PACKET &&
        !posix_capable(process, AETHER_POSIX_CAP_NET_RAW))
        return AETHER_POSIX_ACCESS;
    uint64_t inode = socket_inode();
    if (inode == 0)
        return AETHER_LIMIT;
    /* A socket that has just been made has no peer, and saying otherwise would
     * be inventing one: this is what SO_PEERCRED is refused for, rather than
     * answered with whoever called socket(). */
    struct posix_socket shape;
    int result = posix_socket_init(&shape, domain, type, protocol, NULL);
    if (result != AETHER_OK)
        return result;
    /* The status the caller asked for is part of the descriptor's, and the two
     * bits that make it a socket are added to it rather than put in its place.
     */
    if (domain == AF_INET || domain == AF_INET6 || domain == AF_PACKET ||
        (domain == AF_NETLINK &&
         (protocol == NETLINK_ROUTE || protocol == NETLINK_GENERIC))) {
        result = posix_inet_open(&shape, process);
        if (result != AETHER_OK)
            return result;
    }
    result = posix_install_socket(
        process, inode, status | AETHER_POSIX_READ | AETHER_POSIX_WRITE, flags,
        &shape);
    if (result < 0)
        posix_socket_close(&shape);
    return result;
}

int posix_socket_bind(struct posix_process *process, uint64_t descriptor,
                      const char *path, const char *original) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    if (description->socket->ops->bind == NULL)
        return AETHER_NOT_SUPPORTED;
    int result =
        description->socket->ops->bind(description->socket, process, path);
    if (result == AETHER_OK) {
        if (description->socket->ops == &unix_dgram_ops) {
            struct unix_listener *listener = description->socket->listener;
            listener->name_length = strlen(original);
            if (listener->name_length <= sizeof(listener->bound_name))
                memcpy(listener->bound_name, original, listener->name_length);
        }
        posix_description_publish(description);
    }
    return result;
}

/* Which of the two calls an address is arriving for: the one that gives a
 * socket a name, or the one that reaches the socket a name belongs to. */
enum address_kind { ADDRESS_NAMING, ADDRESS_REACHING };

static int address_request(struct posix_process *process,
                           struct aether_posix_control *control,
                           aether_handle_t memory,
                           const struct aether_completion *completion,
                           uint32_t page, enum address_kind kind) {
    uint64_t descriptor = control->arguments[0];
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return AETHER_BAD_HANDLE;
    const struct posix_socket_ops *ops = description->socket->ops;
    /* Whether the family has the call being made, which is asked before
     * anything is mapped: a family that cannot do this should not be handed a
     * window to fail on. */
    const bool naming = kind == ADDRESS_NAMING;
    if ((naming && ops->bind_address == NULL) ||
        (!naming && ops->connect_address == NULL))
        return AETHER_NOT_SUPPORTED;
    size_t length = (size_t)control->arguments[1], size = 0;
    const void *bytes = &control->arguments[2];
    int64_t window = 0;
    if (memory == 0) {
        if (completion->flags != 0 || completion->offset != 0 ||
            completion->length != 0 || length == 0 ||
            control->arguments[1] >
                sizeof(control->arguments) - 2 * sizeof(uint64_t))
            return AETHER_INVALID;
    } else {
        if (completion->flags != AETHER_COMPLETION_MEMORY ||
            completion->offset != 0 || completion->length == 0 ||
            completion->length > SOCKET_ADDRESS_MAX)
            return AETHER_INVALID;
        length = (size_t)completion->length;
        size = (length + page - 1) & ~((size_t)page - 1);
        window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
        if (window < 0)
            return (int)window;
        bytes = (const void *)(uintptr_t)window;
    }
    int result =
        kind == ADDRESS_NAMING
            ? ops->bind_address(description->socket, process, bytes, length)
            : ops->connect_address(description->socket, bytes, length, process,
                                   (uint32_t)descriptor);
    if (result == AETHER_OK)
        posix_description_publish(description);
    int released =
        window != 0 ? aether_unmap(0, (uint64_t)window, size) : AETHER_OK;
    return result == AETHER_OK ? released : result;
}

int posix_socket_bind_address(struct posix_process *process,
                              struct aether_posix_control *control,
                              aether_handle_t memory,
                              const struct aether_completion *completion,
                              uint32_t page) {
    return address_request(process, control, memory, completion, page,
                           ADDRESS_NAMING);
}

int posix_socket_connect_address(struct posix_process *process,
                                 struct aether_posix_control *control,
                                 aether_handle_t memory,
                                 const struct aether_completion *completion,
                                 uint32_t page) {
    return address_request(process, control, memory, completion, page,
                           ADDRESS_REACHING);
}

int posix_socket_connect(struct posix_process *process, uint64_t descriptor,
                         const char *path,
                         const struct posix_description *target) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    if (description->socket->ops->connect == NULL)
        return AETHER_NOT_SUPPORTED;
    return description->socket->ops->connect(description->socket, path, target,
                                             process, (uint32_t)descriptor);
}

int posix_socket_shutdown(struct posix_process *process, uint64_t descriptor,
                          uint32_t how) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    /* Every family here carries its bytes over the pipe end beside the socket,
     * so the direction is stopped on that end rather than on the socket: what a
     * program on the far side observes is a stream that has ended one way,
     * which is exactly what shutting an end down does. */
    if (description->socket->inet != NULL)
        return posix_inet_shutdown(description->socket, how);
    if (description->pipe == NULL)
        return AETHER_POSIX_NOT_CONNECTED;
    return posix_pipe_shutdown(description->pipe, how);
}

int posix_socket_listen(struct posix_process *process, uint64_t descriptor,
                        uint32_t backlog) {
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    if (description->socket->ops->listen == NULL)
        return AETHER_NOT_SUPPORTED;
    return description->socket->ops->listen(description->socket, backlog,
                                            process);
}

bool posix_socket_accept_ready(struct posix_process *process,
                               uint64_t descriptor) {
    struct posix_description *description =
        socket_description(process, descriptor);
    /* A descriptor that is no longer a socket is a request to run rather than
     * one to keep waiting: what it answers is that the descriptor is gone. */
    if (description == NULL || description->socket->ops->pending == NULL)
        return true;
    return description->socket->ops->pending(description->socket);
}

int posix_socket_accept(struct posix_process *process, uint64_t descriptor,
                        uint32_t status, uint32_t flags, uint32_t *accepted,
                        uint32_t *peer,
                        const struct aether_completion *completion) {
    if ((status & ~AETHER_POSIX_NONBLOCK) != 0 ||
        (flags & ~AETHER_POSIX_FD_CLOEXEC) != 0)
        return AETHER_INVALID;
    struct posix_description *description =
        socket_description(process, descriptor);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    if (description->socket->ops->accept == NULL)
        return AETHER_NOT_SUPPORTED;
    int result = description->socket->ops->accept(
        description->socket, process, status, flags, accepted, peer);
    /* A listener with nothing waiting answers the way a non-blocking accept is
     * answered, and a blocking one waits for the connection instead: the
     * request is parked on its own completion and run again from the top once
     * there is one. */
    if (result != AETHER_BUSY ||
        (description->status & AETHER_POSIX_NONBLOCK) != 0)
        return result;
    process->request->accept_waiting = true;
    process->request->message_completion = *completion;
    return AETHER_OK;
}

/* A listening socket has no ring, and a socket that is not connected yet has
 * none either, so the two questions a readiness probe asks of a stream have no
 * stream to be asked of here. */
bool posix_socket_poll(const struct posix_process *process, uint32_t descriptor,
                       uint32_t direction, int *ready, uint32_t *net_events) {
    *net_events = 0;
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return false;
    const struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL ||
        description->pipe != NULL)
        return false;
    /* A socket that has been connected to a name is a socket with a ring, just
     * as a connected stream socket is. */
    if (description->socket->inet != NULL) {
        *net_events = posix_inet_ready_events(description->socket);
        *ready = (*net_events & (direction != 0 ? AETHER_NET_WRITABLE
                                                : AETHER_NET_READABLE)) != 0;
        return true;
    }
    if (description->socket->destination != NULL) {
        if (direction == 0 && description->socket->inbox == NULL) {
            *ready = 0;
            return true;
        }
        if (direction == 1) {
            struct posix_pipe *ring = NULL;
            int refused = posix_socket_destination(process, descriptor, &ring);
            int writable =
                refused == AETHER_OK ? (posix_pipe_writable(ring) ? 1 : 0) : -1;
            *ready = refused == AETHER_OK && writable == 1;
            return true;
        }
    }
    /* A socket with a queue of connections is asked about that before its inbox
     * is: what makes a listener readable is a connection waiting to be taken,
     * and the inbox it was given when it was bound is where messages would
     * arrive -- which for a socket listening for connections is nowhere, so a
     * listener answered by its inbox would report itself unreadable with a
     * connection waiting on it for ever. */
    if (description->socket->ops->pending != NULL &&
        description->socket->ops->pending(description->socket)) {
        *ready = direction == 0 ? 1 : 0;
        return true;
    }
    /* A socket with an inbox is answered by the inbox rather than here: what
     * makes one of those readable is a message having arrived, and the ring is
     * the only thing that knows. */
    if (description->socket->inbox != NULL)
        return false;
    /* Nothing else is left: a socket that is not connected, not listening and
     * not bound has nothing for either direction to be ready for. */
    *ready = 0;
    return true;
}

struct posix_poll_state *posix_socket_poll_source(struct posix_socket *socket) {
    if (socket->inet != NULL)
        return posix_inet_poll_source(socket);
    if (socket->listener != NULL && socket->ops->pending != NULL)
        return &socket->listener->poll;
    return NULL;
}

int posix_socket_poll_state(struct posix_process *process,
                            struct aether_posix_control *control,
                            uint32_t page) {
    struct posix_description *description =
        socket_description(process, control->arguments[0]);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    struct posix_socket *socket = description->socket;
    if (socket->inet != NULL)
        return posix_inet_poll_state(socket, process, control);
    if (description->pipe != NULL || socket->listener == NULL ||
        socket->ops->pending == NULL)
        return AETHER_NOT_SUPPORTED;
    ulock_lock(&listener_pool.lock);
    struct unix_listener *listener = socket->listener;
    int result = posix_poll_map(&listener->poll, process, control, page,
                                listener->listening && listener->count != 0
                                    ? AETHER_POSIX_POLL_READABLE
                                    : 0);
    ulock_unlock(&listener_pool.lock);
    return result;
}

int posix_socket_address(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion,
                         uint32_t page) {
    uint64_t peer = control->arguments[1];
    if (peer > 1)
        return AETHER_INVALID;
    struct posix_description *description =
        socket_description(process, control->arguments[0]);
    if (description == NULL)
        return AETHER_BAD_HANDLE;
    if (description->socket->ops->address == NULL)
        return AETHER_NOT_SUPPORTED;
    size_t capacity = sizeof(control->arguments) - 2 * sizeof(uint64_t);
    size_t size = 0;
    void *bytes = &control->arguments[2];
    int64_t window = 0;
    if (memory != 0) {
        if (completion->flags != AETHER_COMPLETION_MEMORY ||
            completion->offset != 0 || completion->length == 0 ||
            completion->length > UNIX_PATH_MAX)
            return AETHER_INVALID;
        capacity = (size_t)completion->length;
        size = (capacity + page - 1) & ~((size_t)page - 1);
        window = aether_map_any(0, memory, 0, size,
                                AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (window < 0)
            return (int)window;
        bytes = (void *)(uintptr_t)window;
    } else if (completion->flags != 0 || completion->offset != 0 ||
               completion->length != 0)
        return AETHER_INVALID;
    size_t used = 0;
    bool structured = description->socket->domain != AF_UNIX;
    int result = description->socket->ops->address(
        description->socket, peer != 0, bytes, capacity, &used, &structured);
    int released =
        window != 0 ? aether_unmap(0, (uint64_t)window, size) : AETHER_OK;
    if (result == AETHER_OK && memory == 0 && used > capacity)
        return AETHER_NO_SPACE;
    if (result != AETHER_OK)
        return result;
    control->arguments[0] = used;
    /* What came back travels with the shape it is in, because the two are not
     * the same thing to read: a path goes into a sockaddr_un at the offset a
     * path starts at and is read to a terminator the caller puts there, and a
     * structure goes into the caller's buffer as it stands, length and all. */
    control->arguments[1] = structured ? description->socket->domain : 0;
    return released;
}

/* The same for a name this family keeps rather than one a directory holds: the
 * address a socket bound an abstract name is reached by, with no directory
 * anywhere in it. */
int posix_socket_inbox_held(const char *name, size_t length,
                            struct posix_pipe **ring) {
    struct unix_listener *listener = listener_find_held(name, length);
    if (listener == NULL)
        return AETHER_POSIX_CONNECTION_REFUSED;
    int result = AETHER_POSIX_CONNECTION_REFUSED;
    if (listener->inbox != NULL && listener->inbox->writes != NULL) {
        *ring = listener->inbox->writes;
        result = AETHER_OK;
    }
    session_pool_put(&listener_pool, listener);
    return result;
}

static int inbox_for_entry(const struct posix_process *process,
                           const struct aether_archive_entry *entry,
                           struct posix_pipe **ring) {
    /* A name that is not a socket, or is one nobody bound to receive messages,
     * is a name nothing takes messages. */
    if ((entry->mode & 0170000U) != 0140000U)
        return AETHER_POSIX_CONNECTION_REFUSED;
    if (!posix_credential_access(process, entry, POSIX_ACCESS_WRITE))
        return AETHER_POSIX_ACCESS;
    struct unix_listener *listener = listener_find(entry->identifier);
    if (listener == NULL)
        return AETHER_POSIX_CONNECTION_REFUSED;
    /* The end a sender puts a message through, and null once the name has been
     * let go of: the listener keeps being there until the socket that made it
     * is closed, and what can go first is the end -- `posix_socket_unbind` is
     * the name being taken away, and a message sent after that is one sent to a
     * name that is no longer there. */
    if (listener->inbox == NULL || listener->inbox->writes == NULL) {
        session_pool_put(&listener_pool, listener);
        return AETHER_POSIX_CONNECTION_REFUSED;
    }
    *ring = listener->inbox->writes;
    session_pool_put(&listener_pool, listener);
    return AETHER_OK;
}

/* Where a message a program addressed is to go, read the way its family says.
 */
int posix_socket_addressed_destination(struct posix_process *process,
                                       uint64_t descriptor, const void *address,
                                       size_t length, const void *payload,
                                       size_t payload_length,
                                       struct posix_pipe **ring) {
    *ring = NULL;
    if (length < POSIX_UNIX_PATH_AT)
        return AETHER_INVALID;
    uint16_t family = 0;
    memcpy(&family, address, sizeof(family));
    struct posix_description *description =
        socket_description(process, descriptor);
    /* An address of a family the socket is not is a mistake about the two, and
     * reading it as though it were would be resolving one family's bytes by
     * another's rules. */
    if (description == NULL || description->socket->domain != family)
        return AETHER_INVALID;
    if (family == AF_UNIX) {
        if (length <= POSIX_UNIX_PATH_AT)
            return AETHER_INVALID;
        const char *path = (const char *)address + POSIX_UNIX_PATH_AT;
        size_t room = length - POSIX_UNIX_PATH_AT;
        if (path[0] == 0)
            return posix_socket_inbox_held(path + 1, room - 1, ring);
        char named[UNIX_PATH_MAX];
        if (room >= sizeof(named))
            return AETHER_POSIX_NAME_TOO_LONG;
        memcpy(named, path, room);
        named[room] = 0;
        char canonical[AETHER_POSIX_PATH_MAX];
        struct aether_archive_entry entry;
        int result = posix_resolve(process, named, true, &entry, canonical);
        return result == AETHER_OK ? inbox_for_entry(process, &entry, ring)
                                   : result;
    }
    if (family == AF_NETLINK) {
        if (length < sizeof(struct posix_netlink_address))
            return AETHER_INVALID;
        struct posix_netlink_address named;
        memcpy(&named, address, sizeof(named));
        /* A port names one socket and a group names every socket in it, which
         * is the whole of what an address of this family can say. */
        return netlink_send(description->socket, process, &named, payload,
                            payload_length);
    }
    return AETHER_POSIX_NOT_SUPPORTED;
}

static int unix_inbox(const struct posix_process *process, const char *path,
                      struct posix_pipe **ring) {
    struct aether_archive_entry entry;
    int result = posix_vfs_lookup(path, &entry);
    return result == AETHER_OK ? inbox_for_entry(process, &entry, ring)
                               : result;
}

bool posix_socket_send_resolves_name(const struct posix_process *process,
                                     uint64_t descriptor, bool addressed) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return false;
    const struct posix_description *description =
        process->descriptors[descriptor].description;
    const struct posix_socket *socket =
        description != NULL ? description->socket : NULL;
    return socket != NULL && socket->domain == AF_UNIX &&
           (addressed || socket->destination != NULL);
}

int posix_socket_destination(const struct posix_process *process,
                             uint64_t descriptor, struct posix_pipe **ring) {
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    const struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return AETHER_BAD_HANDLE;
    /* A socket with nowhere to send is not a bad descriptor and not a name that
     * is gone: it is the state every socket of this kind starts in, and the
     * answer a program is given for sending from one is the answer a program
     * sending from an unconnected socket has always been given. */
    if (description->socket->destination == NULL)
        return AETHER_POSIX_NOT_CONNECTED;
    return unix_inbox(process, description->socket->destination, ring);
}

void posix_socket_unbind(uint64_t node) {
    /* The search and the write are under one hold of the lock rather than a
     * search that hands back a pointer to write later: the field being cleared
     * is the one the search matched on, so a write after the lock went back is
     * a write racing with every other search for this same listener. */
    ulock_lock(&listener_pool.lock);
    struct unix_listener *listener = listener_find_locked(node);
    if (listener != NULL)
        listener->node = 0;
    ulock_unlock(&listener_pool.lock);
}

int posix_socket_request(struct posix_process *process,
                         struct aether_posix_control *control,
                         aether_handle_t memory,
                         const struct aether_completion *completion,
                         uint32_t page) {
    bool setting = control->operation == AETHER_POSIX_SETSOCKOPT;
    uint64_t descriptor = control->arguments[0];
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL)
        return AETHER_BAD_HANDLE;
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length == 0 ||
        completion->length > AETHER_POSIX_OPTION_MAX)
        return AETHER_INVALID;
    size_t size = ((size_t)completion->length + page - 1) & ~((size_t)page - 1);
    /* The protection follows the direction, and cannot be the wider of the two
     * for both: a client sending a value shares it for reading alone, and a
     * writable mapping of a region shared that way is refused -- which is how a
     * setsockopt that looks answered comes back refused instead. */
    int64_t window = aether_map_any(
        0, memory, 0, size,
        setting ? AETHER_PROT_READ : AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    void *region = (void *)(uintptr_t)window;
    uint32_t level = (uint32_t)control->arguments[1];
    uint32_t option = (uint32_t)control->arguments[2];
    int result;
    if (setting) {
        result = posix_socket_setsockopt(description->socket, level, option,
                                         region, (size_t)completion->length);
        if (result == AETHER_OK)
            posix_pipe_socket_options(description->pipe,
                                      description->socket->options);
    } else {
        size_t used = 0;
        result = description_getsockopt(description, level, option, region,
                                        (size_t)completion->length, &used);
        /* What came back is shorter than the room whenever the option is
         * smaller than what the caller allowed for, which is the ordinary case:
         * a caller passes a size it cannot know in advance, and the answer says
         * how much of it was used. */
        control->arguments[0] = result == AETHER_OK ? used : 0;
    }
    int released = aether_unmap(0, (uint64_t)window, size);
    return result == AETHER_OK ? released : result;
}
