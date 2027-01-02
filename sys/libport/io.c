#include "port.h"
#include "pty-internal.h"
#include <aether/lock.h>
#include <aether/output.h>
#include <aether/packet.h>
#include <aether/ring.h>
#include <aether/tty.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <poll.h>
#include <port-ipc.h>
#include <port-watch.h>
#include <sys/mman.h>
#include <aether/wait-set.h>
#include <termios.h>
#include <time.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <sys/vfs.h>
#include <sys/statvfs.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <aether/ambus.h>
#include <native-net/net.h>

#define PIPE_CAPACITY (64 * 1024)

/* A descriptor is local to a port. Only the position or pipe cursors need
 * to follow duplicates across a process boundary. */
enum kind {
    TERMINAL,
    DISCARD,
    REGULAR,
    DIRECTORY,
    PATH,
    PIPE_SOURCE,
    PIPE_SINK,
    PTY_MASTER,
    PTY_SLAVE,
    MEMORY,
    IMAGE,
    QUEUE,
    EVENT,
    TIMER,
    WATCH,
    ZERO,
    NETWORK
};
struct record {
    int fd, flags;
    enum kind kind;
    int protocol;
    bool listening;
    uint64_t id;
    aether_handle_t state, data, guard;
    size_t mapped;
};

struct edge {
    struct slot *watch, *source;
    struct edge *next, **prev, *sibling, **back;
    struct port_event event;
};

struct wait_item {
    struct slot *source;
    size_t parent;
    struct pollfd poll;
    uint32_t revision;
    void *data;
};

struct wait_list {
    struct uwait_set queues;
    struct wait_item *items;
    struct aether_futex_wait *words;
    size_t count, capacity;
};

static void clear_list(struct wait_list *list) {
    uwait_destroy(&list->queues);
    free(list->items);
    free(list->words);
}

struct slot {
    struct slot *next;
    atomic_size_t references, cursor;
    _Atomic uint32_t revision;
    struct edge *members, *watchers;
    struct wait_list cache;
    int signal;
    struct sigaction previous;
    struct record r;
    struct aether_stream_state *shared;
    aether_handle_t queue;
    const struct aether_queue_header *mapping;
    struct port_channel *channel;
    struct device_lane *lane;
    void *view;
    size_t length;
};

static struct slot *lookup(int fd);
static int install(struct record record);

static void remove_edge(struct edge *e) {
    if ((*e->prev = e->next))
        e->next->prev = e->prev;
    if ((*e->back = e->sibling))
        e->sibling->back = e->back;
    aether_ring_notify(&e->watch->revision);
    free(e);
}

#define PORT_STARTUP UINT64_C(0x504f5254494f3031)
struct startup {
    struct aether_stdio_startup io;
    size_t count, children;
    struct port_signals signals;
    uint64_t reaped_ns;
    pid_t parent, group;
    mode_t mask;
    struct record descriptors[];
};

static struct slot *slots;
static struct ulock slots_lock = ULOCK_INITIALIZER;
static char *cwd;
static mode_t creation_mask = 0022;
static struct device_session console;
static struct native_net network;
static struct ulock network_lock = ULOCK_INITIALIZER;
static int network_status;
static void port_socket_address_encode(const struct sockaddr *address,
                                       socklen_t length,
                                       struct aether_net_address *native);
static void port_socket_address_decode(const struct aether_net_address *native,
                                       struct sockaddr *address,
                                       socklen_t *length);
static struct device_lane *input, *output;
static bool terminal_reader;

static void network_event(const struct aether_net_control *event) {
    (void)event;
}

static int connect_network(void) {
    ulock_lock(&network_lock);
    if (!network.channel && !network_status) {
        network.event = network_event;
        network.complete = network_event;
        network_status =
            native_net_open(&network, aether_entry_bootstrap()->endpoint,
                            AETHER_NET_TRANSFER_MAX);
    }
    int status = network_status;
    ulock_unlock(&network_lock);
    return status ? port_status(status) : 0;
}

int port_socket_request(int fd, struct aether_net_control *request) {
    struct slot *slot = lookup(fd);
    if (!slot || slot->r.kind != NETWORK)
        return port_error(EBADF);
    if (connect_network())
        return -1;
    ulock_lock(&network_lock);
    request->socket = slot->r.id;
    int status = native_net_call(&network, request, 0, 0, 0);
    ulock_unlock(&network_lock);
    return status ? port_status(status) : 0;
}

int port_socket_control(struct aether_net_control *request, void *data,
                        size_t length, bool output) {
    if (connect_network())
        return -1;
    if (length > network.size)
        return port_error(EMSGSIZE);
    ulock_lock(&network_lock);
    if (!output && length)
        memcpy(network.bytes, data, length);
    int status = native_net_call(&network, request, length ? network.memory : 0,
                                 0, length);
    if (!status && output && length)
        memcpy(data, network.bytes, request->length);
    ulock_unlock(&network_lock);
    return status ? port_status(status) : 0;
}

int port_resolve_name(const char *name, int family,
                      struct aether_net_address **addresses, size_t *count) {
    if (!name || !addresses || !count ||
        (family != AF_UNSPEC && family != AF_INET && family != AF_INET6))
        return port_error(EINVAL);
    *addresses = NULL;
    *count = 0;
    size_t length = strlen(name) + 1;
    if (length > 256)
        return port_error(EINVAL);
    if (connect_network())
        return -1;
    if (length > network.size)
        return port_error(EMSGSIZE);
    ulock_lock(&network_lock);
    memcpy(network.bytes, name, length);
    struct aether_net_control request = {.operation = AETHER_NET_RESOLVE,
                                         .length = (uint32_t)length,
                                         .value = (uint32_t)family};
    int status =
        native_net_call(&network, &request, network.memory, 0, network.size);
    if (!status &&
        (request.length > network.size ||
         request.length % sizeof(struct aether_net_address) != 0 ||
         request.value != request.length / sizeof(struct aether_net_address)))
        status = AETHER_FAULT;
    if (!status && request.value != 0) {
        size_t bytes = request.value * sizeof(struct aether_net_address);
        *addresses = malloc(bytes);
        if (!*addresses)
            status = AETHER_NO_MEMORY;
        else {
            memcpy(*addresses, network.bytes, bytes);
            *count = request.value;
        }
    }
    ulock_unlock(&network_lock);
    if (status) {
        free(*addresses);
        *addresses = NULL;
        return port_status(status);
    }
    return 0;
}

int port_network_interfaces(struct aether_net_interface **interfaces,
                            size_t *count) {
    if (!interfaces || !count)
        return port_error(EINVAL);
    *interfaces = NULL;
    *count = 0;
    if (connect_network())
        return -1;
    ulock_lock(&network_lock);
    struct aether_net_control request = {.operation = AETHER_NET_INTERFACES};
    int status =
        native_net_call(&network, &request, network.memory, 0, network.size);
    if (!status &&
        (request.length > network.size ||
         request.length % sizeof(struct aether_net_interface) != 0 ||
         request.value != request.length / sizeof(struct aether_net_interface)))
        status = AETHER_FAULT;
    if (!status && request.value != 0) {
        size_t bytes = request.value * sizeof(struct aether_net_interface);
        *interfaces = malloc(bytes);
        if (!*interfaces)
            status = AETHER_NO_MEMORY;
        else {
            memcpy(*interfaces, network.bytes, bytes);
            *count = request.value;
        }
    }
    ulock_unlock(&network_lock);
    if (status) {
        free(*interfaces);
        *interfaces = NULL;
        return port_status(status);
    }
    return 0;
}

int port_dns_query(const unsigned char *query, size_t query_length,
                   unsigned char *answer, size_t answer_capacity,
                   size_t *answer_length) {
    if (!query || !answer || !answer_length || query_length == 0 ||
        query_length > UINT32_MAX)
        return port_error(EINVAL);
    *answer_length = 0;
    if (connect_network())
        return -1;
    if (query_length > network.size)
        return port_error(EMSGSIZE);
    ulock_lock(&network_lock);
    memcpy(network.bytes, query, query_length);
    struct aether_net_control request = {.operation = AETHER_NET_DNS_QUERY,
                                         .length = (uint32_t)query_length};
    int status =
        native_net_call(&network, &request, network.memory, 0, network.size);
    if (!status && request.length > network.size)
        status = AETHER_FAULT;
    if (!status && request.length > answer_capacity)
        status = AETHER_NO_SPACE;
    if (!status) {
        memcpy(answer, network.bytes, request.length);
        *answer_length = request.length;
    }
    ulock_unlock(&network_lock);
    return status ? port_status(status) : 0;
}

int port_socket_adopt(uint64_t socket, int family, int type) {
    if (!socket)
        return port_error(EBADF);
    return install((struct record){.kind = NETWORK,
                                   .flags = O_RDWR,
                                   .protocol = type,
                                   .id = socket,
                                   .mapped = (size_t)family});
}

static void port_socket_address_encode(const struct sockaddr *address,
                                       socklen_t length,
                                       struct aether_net_address *native) {
    memset(native, 0, sizeof(*native));
    native->family = (uint16_t)address->sa_family;
    if (native->family == AF_INET && length >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = (const void *)address;
        native->port = in->sin_port;
        memcpy(native->bytes, &in->sin_addr, sizeof(in->sin_addr));
    } else if (native->family == AF_INET6 &&
               length >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const void *)address;
        native->port = in6->sin6_port;
        native->scope = in6->sin6_scope_id;
        memcpy(native->bytes, &in6->sin6_addr, sizeof(in6->sin6_addr));
    }
}

static void port_socket_address_decode(const struct aether_net_address *native,
                                       struct sockaddr *address,
                                       socklen_t *length) {
    size_t size = native->family == AF_INET    ? sizeof(struct sockaddr_in)
                  : native->family == AF_INET6 ? sizeof(struct sockaddr_in6)
                                               : 0;
    if (!size)
        return;
    socklen_t available = *length;
    *length = (socklen_t)size;
    memset(address, 0, available < size ? available : size);
    if (native->family == AF_INET && available >= size) {
        struct sockaddr_in *in = (void *)address;
        in->sin_family = AF_INET;
        in->sin_port = native->port;
        memcpy(&in->sin_addr, native->bytes, sizeof(in->sin_addr));
    } else if (native->family == AF_INET6 && available >= size) {
        struct sockaddr_in6 *in6 = (void *)address;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = native->port;
        in6->sin6_scope_id = native->scope;
        memcpy(&in6->sin6_addr, native->bytes, sizeof(in6->sin6_addr));
    }
}

static int port_socket_address_request(int fd, uint32_t peer,
                                       struct sockaddr *address,
                                       socklen_t *length) {
    struct aether_net_control request = {.operation = AETHER_NET_ADDRESS,
                                         .value = peer};
    int status = port_socket_request(fd, &request);
    if (!status && address && length)
        port_socket_address_decode(&request.address, address, length);
    return status;
}

int socket(int family, int type, int protocol) {
    int socket_flags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    type &= ~(SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (socket_flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK))
        return port_error(EINVAL);
    int fd = port_socket_create(family, type, protocol);
    if (fd >= 0) {
        struct slot *slot = lookup(fd);
        if (slot) {
            if (socket_flags & SOCK_CLOEXEC)
                slot->r.flags |= O_CLOEXEC;
            if (socket_flags & SOCK_NONBLOCK)
                slot->r.flags |= O_NONBLOCK;
        }
    }
    return fd;
}

int bind(int fd, const struct sockaddr *address, socklen_t length) {
    if (!address ||
        (address->sa_family == AF_INET    ? length < sizeof(struct sockaddr_in)
         : address->sa_family == AF_INET6 ? length < sizeof(struct sockaddr_in6)
                                          : true))
        return port_error(EINVAL);
    struct aether_net_control request = {.operation = AETHER_NET_BIND};
    port_socket_address_encode(address, length, &request.address);
    return port_socket_request(fd, &request);
}

int connect(int fd, const struct sockaddr *address, socklen_t length) {
    if (!address ||
        (address->sa_family == AF_INET    ? length < sizeof(struct sockaddr_in)
         : address->sa_family == AF_INET6 ? length < sizeof(struct sockaddr_in6)
                                          : true))
        return port_error(EINVAL);
    struct aether_net_control request = {.operation = AETHER_NET_CONNECT};
    port_socket_address_encode(address, length, &request.address);
    return port_socket_request(fd, &request);
}

int listen(int fd, int backlog) {
    if (backlog < 0)
        return port_error(EINVAL);
    int status = port_socket_request(
        fd, &(struct aether_net_control){.operation = AETHER_NET_LISTEN,
                                         .value = (uint32_t)backlog});
    if (!status) {
        struct slot *slot = lookup(fd);
        if (slot)
            slot->r.listening = true;
    }
    return status;
}

int accept4(int fd, struct sockaddr *address, socklen_t *length, int flags) {
    if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK))
        return port_error(EINVAL);
    struct aether_net_control request = {.operation = AETHER_NET_ACCEPT};
    int status = port_socket_request(fd, &request);
    if (status)
        return -1;
    int accepted =
        port_socket_adopt(request.socket, request.address.family, SOCK_STREAM);
    if (accepted < 0)
        return accepted;
    struct slot *slot = lookup(accepted);
    if (slot) {
        if (flags & SOCK_CLOEXEC)
            slot->r.flags |= O_CLOEXEC;
        if (flags & SOCK_NONBLOCK)
            slot->r.flags |= O_NONBLOCK;
    }
    if (address && length)
        port_socket_address_decode(&request.address, address, length);
    return accepted;
}

int accept(int fd, struct sockaddr *address, socklen_t *length) {
    return accept4(fd, address, length, 0);
}

int getsockname(int fd, struct sockaddr *address, socklen_t *length) {
    return port_socket_address_request(fd, 0, address, length);
}

int getpeername(int fd, struct sockaddr *address, socklen_t *length) {
    return port_socket_address_request(fd, 1, address, length);
}

int shutdown(int fd, int how) {
    if (how < SHUT_RD || how > SHUT_RDWR)
        return port_error(EINVAL);
    return port_socket_request(
        fd, &(struct aether_net_control){.operation = AETHER_NET_SHUTDOWN,
                                         .value = (uint32_t)how});
}

int setsockopt(int fd, int level, int option, const void *value,
               socklen_t length) {
    if (!value || length < sizeof(int))
        return port_error(EINVAL);
    if (level != SOL_SOCKET && level != IPPROTO_TCP)
        return port_error(ENOPROTOOPT);
    int enabled;
    memcpy(&enabled, value, sizeof(enabled));
    if (option != SO_REUSEADDR && option != SO_KEEPALIVE &&
        !(level == IPPROTO_TCP && option == TCP_NODELAY))
        return port_error(ENOPROTOOPT);
    return port_socket_request(
        fd, &(struct aether_net_control){.operation = AETHER_NET_OPTION,
                                         .value = (uint32_t)option,
                                         .flags = enabled != 0});
}

int getsockopt(int fd, int level, int option, void *value, socklen_t *length) {
    if (!value || !length || *length < sizeof(int) || level != SOL_SOCKET)
        return port_error(EINVAL);
    struct slot *slot = lookup(fd);
    if (!slot || slot->r.kind != NETWORK)
        return port_error(EBADF);
    if (option == SO_TYPE || option == SO_DOMAIN || option == SO_ACCEPTCONN) {
        int result = option == SO_TYPE     ? slot->r.protocol
                     : option == SO_DOMAIN ? (int)slot->r.mapped
                                           : slot->r.listening;
        memcpy(value, &result, sizeof(result));
        *length = sizeof(result);
        return 0;
    }
    struct aether_net_control request = {.operation = AETHER_NET_GET_OPTION,
                                         .value = (uint32_t)option};
    if (option == SO_ERROR) {
        request.operation = AETHER_NET_STATUS;
        request.flags = 1;
    } else
        return port_error(ENOPROTOOPT);
    int status = port_socket_request(fd, &request);
    if (status)
        return status;
    int result = (int)request.flags;
    memcpy(value, &result, sizeof(result));
    *length = sizeof(result);
    return 0;
}

ssize_t sendto(int fd, const void *buffer, size_t length, int flags,
               const struct sockaddr *address, socklen_t address_length) {
    (void)address_length;
    if (flags & ~(MSG_NOSIGNAL | MSG_DONTWAIT) || address)
        return port_error(ENOTSUP);
    return port_socket_transfer(fd, (void *)buffer, length, true, flags);
}

ssize_t send(int fd, const void *buffer, size_t length, int flags) {
    return sendto(fd, buffer, length, flags, NULL, 0);
}

ssize_t recvfrom(int fd, void *buffer, size_t length, int flags,
                 struct sockaddr *address, socklen_t *address_length) {
    if (flags & ~(MSG_PEEK | MSG_DONTWAIT))
        return port_error(ENOTSUP);
    ssize_t result = port_socket_transfer(fd, buffer, length, false, flags);
    if (result >= 0 && address && address_length)
        (void)port_socket_address_request(fd, 1, address, address_length);
    return result;
}

ssize_t recv(int fd, void *buffer, size_t length, int flags) {
    return recvfrom(fd, buffer, length, flags, NULL, NULL);
}

ssize_t sendmsg(int fd, const struct msghdr *message, int flags) {
    if (!message || message->msg_name || message->msg_control || flags)
        return port_error(ENOTSUP);
    ssize_t total = 0;
    for (size_t i = 0; i < message->msg_iovlen; ++i) {
        ssize_t sent = send(fd, message->msg_iov[i].iov_base,
                            message->msg_iov[i].iov_len, flags);
        if (sent < 0)
            return total ? total : sent;
        total += sent;
        if ((size_t)sent < message->msg_iov[i].iov_len)
            break;
    }
    return total;
}

ssize_t recvmsg(int fd, struct msghdr *message, int flags) {
    if (!message || message->msg_name || message->msg_control || flags)
        return port_error(ENOTSUP);
    ssize_t total = 0;
    for (size_t i = 0; i < message->msg_iovlen; ++i) {
        ssize_t received = recv(fd, message->msg_iov[i].iov_base,
                                message->msg_iov[i].iov_len, flags);
        if (received < 0)
            return total ? total : received;
        total += received;
        if ((size_t)received < message->msg_iov[i].iov_len)
            break;
    }
    return total;
}

int port_socket_create(int family, int type, int protocol) {
    if (connect_network())
        return -1;
    uint32_t transport;
    if (type == SOCK_STREAM)
        transport = AETHER_NET_TCP;
    else if (type == SOCK_DGRAM)
        transport = AETHER_NET_UDP;
    else
        return port_error(EPROTONOSUPPORT);
    if ((family != AF_INET && family != AF_INET6) ||
        (protocol &&
         protocol != (type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP)))
        return port_error(EAFNOSUPPORT);
    struct aether_net_control request = {.operation = AETHER_NET_CREATE,
                                         .address.family = (uint16_t)family,
                                         .value = transport};
    ulock_lock(&network_lock);
    int status = native_net_call(&network, &request, 0, 0, 0);
    ulock_unlock(&network_lock);
    if (status)
        return port_status(status);
    return port_socket_adopt(request.socket, family, type);
}

ssize_t port_socket_transfer(int fd, void *data, size_t length, bool writing,
                             int flags) {
    struct slot *slot = lookup(fd);
    if (!slot || slot->r.kind != NETWORK)
        return port_error(EBADF);
    if (connect_network())
        return -1;
    size_t capacity = length < network.size ? length : network.size;
    if (!capacity)
        return 0;
    ulock_lock(&network_lock);
    if (writing)
        memcpy(network.bytes, data, capacity);
    struct aether_net_control request = {
        .operation = writing ? AETHER_NET_SEND : AETHER_NET_RECEIVE,
        .socket = slot->r.id,
        .length = (uint32_t)capacity,
        .flags = !writing && (flags & MSG_PEEK) ? AETHER_NET_PEEK : 0};
    int status =
        native_net_call(&network, &request, network.memory, 0, capacity);
    if (!status && !writing)
        memcpy(data, network.bytes, request.length);
    ulock_unlock(&network_lock);
    return status ? port_status(status) : (ssize_t)request.length;
}

static int connect_console(void) {
    if (console.channel)
        return 0;
    int status = device_connect(&console, aether_entry_bootstrap()->endpoint,
                                "tty/0", TTY_PROTOCOL, TTY_OUTPUT | TTY_INPUT,
                                TTY_SETTINGS | TTY_EVENTS);
    if (!status)
        status = device_attach(&console, TTY_INPUT, DEVICE_FROM_DRIVER,
                               AETHER_PAGE_SIZE, &input);
    if (!status)
        status = device_attach(&console, TTY_OUTPUT, DEVICE_TO_DRIVER,
                               AETHER_PAGE_SIZE * 4, &output);
    if (status)
        device_disconnect(&console);
    return port_status(status);
}

static uint32_t input_mode = TTY_DEFAULT;

static int focus(void) {
    struct device_rpc request = {.method = TTY_FOCUS};
    int status = device_control(&console, &request);
    if (!status)
        input_mode = (uint32_t)request.arg[0];
    return status;
}

static void release_focus(void) {
    (void)device_control(&console, &(struct device_rpc){.method = TTY_RELEASE});
}

static ssize_t terminal_input(void *buffer, size_t capacity, int flags) {
    if (connect_console())
        return -1;
    void *span;
    size_t bytes;
    int status = device_span(input, &span, &bytes);
    if (status == AETHER_BUSY) {
        status = focus();
        if (status)
            return port_status(status);
        while ((status = device_span(input, &span, &bytes)) == AETHER_BUSY) {
            if (flags & O_NONBLOCK) {
                release_focus();
                return port_error(EAGAIN);
            }
            uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                UINT64_C(500000000);
            status = device_wait(input, port_deadline(deadline));
            if (status == AETHER_TIMED_OUT) {
                if (port_timer_check()) {
                    release_focus();
                    return -1;
                }
                status = aether_channel_status(console.channel);
            }
            if (status) {
                release_focus();
                return port_status(status);
            }
        }
    }
    if (status)
        return port_status(status);
    if (bytes > capacity)
        bytes = capacity;
    memcpy(buffer, span, bytes);
    (void)device_advance(input, bytes);
    unsigned char last = ((unsigned char *)buffer)[bytes - 1];
    if (last == 3 && (input_mode & TTY_SIGNALS)) {
        raise(SIGINT);
        return port_error(EINTR);
    }
    return (ssize_t)(bytes - (last == 4 && (input_mode & TTY_CANONICAL)));
}

static ssize_t terminal_output(const void *buffer, size_t bytes) {
    if (connect_console())
        return -1;
    size_t used = 0;
    while (used < bytes) {
        void *span;
        size_t available;
        int status = device_span(output, &span, &available);
        if (status == AETHER_OK) {
            if (available > bytes - used)
                available = bytes - used;
            memcpy(span, (const uint8_t *)buffer + used, available);
            status = device_advance(output, available);
            if (status)
                return port_status(status);
            used += available;
        } else if (status != AETHER_BUSY)
            return port_status(status);
        do {
            status = device_control(&console,
                                    &(struct device_rpc){.method = TTY_FLUSH});
            if (status == AETHER_BUSY)
                (void)aether_wait_queues(
                    NULL, 0,
                    (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        UINT64_C(1000000));
        } while (status == AETHER_BUSY);
        if (status)
            return port_status(status);
    }
    return (ssize_t)used;
}

static struct slot **find(int fd) {
    struct slot **link = &slots;
    while (*link && (*link)->r.fd < fd)
        link = &(*link)->next;
    return link;
}

static struct slot *lookup(int fd) {
    ulock_lock(&slots_lock);
    struct slot *s = *find(fd);
    ulock_unlock(&slots_lock);
    if (s && s->r.fd == fd)
        return s;
    errno = EBADF;
    return NULL;
}

static bool is_pipe(const struct slot *s) {
    return s->r.kind == PIPE_SOURCE || s->r.kind == PIPE_SINK;
}

static struct aether_pty *terminal_pair(struct slot *s) {
    if (!s || (s->r.kind != PTY_MASTER && s->r.kind != PTY_SLAVE))
        return NULL;
    return (struct aether_pty *)s->shared;
}

static void release(struct slot *s) {
    if (atomic_fetch_sub_explicit(&s->references, 1, memory_order_acq_rel) != 1)
        return;
    if (s->r.kind == WATCH)
        clear_list(&s->cache);
    if (s->r.kind == NETWORK && network.channel) {
        bool last_socket = true;
        ulock_lock(&slots_lock);
        for (struct slot *other = slots; other; other = other->next) {
            if (other->r.kind == NETWORK && other->r.id == s->r.id) {
                last_socket = false;
                break;
            }
        }
        ulock_unlock(&slots_lock);
        if (last_socket) {
            struct aether_net_control request = {.operation = AETHER_NET_CLOSE,
                                                 .socket = s->r.id};
            ulock_lock(&network_lock);
            (void)native_net_call(&network, &request, 0, 0, 0);
            ulock_unlock(&network_lock);
        }
    }
    if (s->channel)
        port_destroy_channel(s->channel);
    if (s->shared)
        (void)aether_unmap(0, (uintptr_t)s->shared, s->r.mapped);
    if (s->view)
        (void)aether_unmap(0, (uintptr_t)s->view, s->length);
    if (s->r.guard)
        (void)aether_destroy_handle(s->r.guard);
    if (s->r.data)
        (void)aether_destroy_handle(s->r.data);
    if (s->r.state)
        (void)aether_destroy_handle(s->r.state);
    free(s);
}

/* Watch the foreground command and its terminal in the same kernel wait.
 * The shell must not consume input or take focus away from a reading child. */
int port_terminal_wait(const aether_handle_t *anchors, size_t count,
                       uint64_t deadline) {
    struct slot *s = NULL;
    if (terminal_reader) {
        ulock_lock(&slots_lock);
        s = *find(STDIN_FILENO);
        if (s && s->r.fd == STDIN_FILENO)
            atomic_fetch_add(&s->references, 1);
        else
            s = NULL;
        ulock_unlock(&slots_lock);
    }
    struct tty_events *events = NULL;
    if (s && s->r.kind == PTY_SLAVE) {
        events = &terminal_pair(s)->events;
    } else if (s && s->r.kind == TERMINAL && (console.features & TTY_EVENTS)) {
        struct device_lane *lane = device_lane_find(console.lanes, TTY_EVENTS);
        struct device_rpc watch = {.method = TTY_WATCH, .arg = {1}};
        if ((lane || !device_attach(&console, TTY_EVENTS, DEVICE_WINDOW,
                                    sizeof(*events), &lane)) &&
            !device_control(&console, &watch))
            events = lane->mapping;
    }
    struct aether_futex_wait word = {0};
    if (events)
        word.address = (uintptr_t)&events->interrupt;
    int status = aether_wait_programs(anchors, count, events ? &word : NULL,
                                      events != NULL, deadline);
    if (events) {
        if (s->r.kind == TERMINAL)
            device_control(&console, &(struct device_rpc){.method = TTY_WATCH});
        if (atomic_exchange(&events->interrupt, 0))
            for (size_t i = 0; i < count; ++i)
                aether_stop_program(anchors[i], 128 + SIGINT);
        if (status == AETHER_BUSY)
            status = AETHER_OK;
    }
    if (s)
        release(s);
    return status;
}

static int install(struct record record) {
    struct slot *s = calloc(1, sizeof(*s));
    if (!s) {
        if (record.guard)
            (void)aether_destroy_handle(record.guard);
        if (record.data)
            (void)aether_destroy_handle(record.data);
        if (record.state)
            (void)aether_destroy_handle(record.state);
        return port_error(ENOMEM);
    }
    atomic_init(&s->references, 1);
    s->r = record;
    if (record.state) {
        int64_t address = aether_map_any(0, record.state, 0, record.mapped,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            release(s);
            return port_status((int)address);
        }
        s->shared = (void *)(uintptr_t)address;
        struct aether_pty *pty = terminal_pair(s);
        if ((is_pipe(s) || pty) && !s->r.guard) {
            _Atomic uint32_t *word;
            if (pty)
                word = s->r.kind == PTY_MASTER ? &pty->master_closed
                                               : &pty->slave_closed;
            else
                word = s->r.kind == PIPE_SOURCE ? &s->shared->read_closed
                                                : &s->shared->write_closed;
            int64_t guard = aether_futex_guard((uint32_t *)word);
            if (guard < 0) {
                release(s);
                return port_status((int)guard);
            }
            s->r.guard = (aether_handle_t)guard;
        }
    }
    ulock_lock(&slots_lock);
    struct slot **link = find(record.fd);
    while (*link && (*link)->r.fd == s->r.fd) {
        if (s->r.fd == INT_MAX) {
            ulock_unlock(&slots_lock);
            release(s);
            return port_error(EMFILE);
        }
        ++s->r.fd;
        link = &(*link)->next;
    }
    s->next = *link;
    *link = s;
    ulock_unlock(&slots_lock);
    return s->r.fd;
}

static bool is_memory(const struct slot *s) {
    return s->r.kind == MEMORY || s->r.kind == IMAGE;
}

aether_handle_t port_image_memory(int fd, size_t *length) {
    struct slot *s = lookup(fd);
    if (!s || s->r.kind != IMAGE)
        return 0;
    if (length)
        *length = s->r.mapped;
    return s->r.data;
}

int port_memory_import(aether_handle_t handle, size_t length,
                       enum port_memory_type type) {
    if (!handle || !length) {
        if (handle)
            (void)aether_destroy_handle(handle);
        return port_error(EINVAL);
    }
    return install((struct record){
        .kind = type == PORT_MEMORY_IMAGE ? IMAGE : MEMORY,
        .data = handle,
        .mapped = length,
        .flags =
            O_CLOEXEC | (type == PORT_MEMORY_WRITABLE ? O_RDWR : O_RDONLY)});
}

int port_memory_create(size_t size) {
    int64_t handle = aether_memory_create_shared(size, PROT_READ | PROT_WRITE);
    if (handle < 0)
        return port_status((int)handle);
    return port_memory_import((aether_handle_t)handle, size,
                              PORT_MEMORY_WRITABLE);
}

int port_pipe_import(aether_handle_t memory, size_t length,
                     aether_handle_t guard, uint64_t flags) {
    if (!guard || length <= sizeof(struct aether_stream_state)) {
        if (guard)
            aether_destroy_handle(guard);
        aether_destroy_handle(memory);
        return port_error(EPROTO);
    }
    bool source = flags & AETHER_PACKET_READ_ONLY;
    return install((struct record){
        .kind = source ? PIPE_SOURCE : PIPE_SINK,
        .state = memory,
        .guard = guard,
        .mapped = length,
        .flags = O_CLOEXEC | (source ? O_RDONLY : O_WRONLY) |
                 ((flags & AETHER_PACKET_PIPE_NONBLOCK) ? O_NONBLOCK : 0)});
}

int port_export(int fd, struct device_cap *cap, uint64_t *flags,
                aether_handle_t *guard) {
    struct slot *s = lookup(fd);
    if (!s || (!is_memory(s) && !is_pipe(s) && s->r.kind != EVENT))
        return port_error(EBADF);
    *guard = s->r.guard;
    *flags = s->r.kind == EVENT   ? AETHER_PACKET_EVENT
             : s->r.kind == IMAGE ? AETHER_PACKET_IMAGE
                                  : 0;
    *cap = (struct device_cap){.handle = is_memory(s) ? s->r.data : s->r.state,
                               .length = s->r.mapped,
                               .rights = AETHER_RIGHT_TRANSFER |
                                         AETHER_RIGHT_DUPLICATE |
                                         AETHER_RIGHT_MAP | AETHER_RIGHT_READ};
    if (is_pipe(s)) {
        /* Both ends update the shared cursors, even the read end. */
        *flags = AETHER_PACKET_PIPE;
        if (s->r.flags & O_NONBLOCK)
            *flags |= AETHER_PACKET_PIPE_NONBLOCK;
    }
    if (is_pipe(s) || (s->r.flags & O_ACCMODE))
        cap->rights |= AETHER_RIGHT_WRITE;
    if (!(s->r.flags & O_ACCMODE))
        *flags |= AETHER_PACKET_READ_ONLY;
    if (s->r.kind == IMAGE)
        cap->rights |= AETHER_RIGHT_INSPECT;
    return 0;
}

static size_t page_length(size_t length) {
    size_t mask = AETHER_PAGE_SIZE - 1;
    return length > SIZE_MAX - mask ? 0 : (length + mask) & ~mask;
}

void *mmap(void *hint, size_t size, int prot, int flags, int fd, off_t offset) {
    size_t length = page_length(size);
    int mode = flags & (MAP_SHARED | MAP_PRIVATE);
    if (!length || offset < 0 || (offset & (AETHER_PAGE_SIZE - 1)) ||
        (uint64_t)offset > SIZE_MAX ||
        (mode != MAP_SHARED && mode != MAP_PRIVATE) ||
        (flags & ~(MAP_SHARED | MAP_PRIVATE | MAP_ANONYMOUS))) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if ((flags & MAP_ANONYMOUS) && mode == MAP_PRIVATE) {
        int64_t address = aether_map(
            &(struct aether_map_options){.version = AETHER_MAP_OPTIONS_VERSION,
                                         .flags = AETHER_MAP_ANONYMOUS,
                                         .length = length,
                                         .protections = (uint32_t)prot,
                                         .hint = (uintptr_t)hint});
        if (address >= 0)
            return (void *)(uintptr_t)address;
        port_status((int)address);
        return MAP_FAILED;
    }
    aether_handle_t memory;
    if (flags & MAP_ANONYMOUS) {
        int64_t handle = aether_memory_create_shared(length, prot);
        if (handle < 0) {
            port_status((int)handle);
            return MAP_FAILED;
        }
        memory = (aether_handle_t)handle;
    } else {
        struct slot *s = lookup(fd);
        if (!s || (!is_memory(s) && s->r.kind != REGULAR)) {
            errno = EBADF;
            return MAP_FAILED;
        }
        memory = s->r.data;
    }
    int64_t address = aether_map(&(struct aether_map_options){
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = mode == MAP_SHARED ? AETHER_MAP_SHARED : AETHER_MAP_PRIVATE,
        .memory = memory,
        .length = length,
        .protections = (uint32_t)prot,
        .offset = (uint64_t)offset,
        .hint = (uintptr_t)hint});
    if (flags & MAP_ANONYMOUS)
        (void)aether_destroy_handle(memory);
    if (address < 0) {
        port_status((int)address);
        return MAP_FAILED;
    }
    return (void *)(uintptr_t)address;
}

int munmap(void *address, size_t length) {
    return port_status(
        aether_unmap(0, (uintptr_t)address, page_length(length)));
}

int mprotect(void *address, size_t length, int prot) {
    return port_status(aether_protect(0, (uintptr_t)address,
                                      page_length(length), (uint32_t)prot));
}

int port_install_channel(struct port_channel *channel,
                         const struct device_port *port) {
    if (!port->queue || !port->mapping)
        return port_error(EINVAL);
    int fd = install((struct record){.kind = QUEUE,
                                     .flags = O_CLOEXEC | O_NONBLOCK | O_RDWR});
    if (fd >= 0) {
        struct slot *s = lookup(fd);
        s->queue = port->queue;
        s->mapping = port->mapping;
        s->channel = channel;
    }
    return fd;
}

int port_lane_open(struct device_lane *lane) {
    if (!lane || lane->window)
        return port_error(EINVAL);
    int fd = install(
        (struct record){.kind = QUEUE,
                        .flags = O_CLOEXEC | O_NONBLOCK |
                                 (lane->producer ? O_WRONLY : O_RDONLY)});
    if (fd >= 0)
        lookup(fd)->lane = lane;
    return fd;
}

int port_queue_open(aether_handle_t queue,
                    const struct aether_queue_header *mapping) {
    return port_install_channel(
        NULL, &(struct device_port){.queue = queue, .mapping = mapping});
}

struct port_channel *port_get_channel(int fd) {
    struct slot *s = lookup(fd);
    if (!s || !s->channel)
        errno = EBADF;
    return s ? s->channel : NULL;
}

int close(int fd) {
    ulock_lock(&slots_lock);
    struct slot **link = find(fd);
    struct slot *s = *link;
    if (!s || s->r.fd != fd) {
        ulock_unlock(&slots_lock);
        return port_error(EBADF);
    }
    *link = s->next;
    while (s->members)
        remove_edge(s->members);
    while (s->watchers)
        remove_edge(s->watchers);
    if (s->r.kind == WATCH)
        aether_ring_notify(&s->revision);
    if (s->signal)
        sigaction(s->signal, &s->previous, NULL);
    ulock_unlock(&slots_lock);
    release(s);
    return 0;
}

void port_close_all(void) {
    while (slots)
        close(slots->r.fd);
    device_disconnect(&console);
    port_tree_close();
    free(cwd);
    cwd = NULL;
}

void port_fork_child(void) {
    ulock_init(&slots_lock);
    aether_channel_fork_child();
    port_tree_fork_child();
    device_abandon(&console);
    input = output = NULL;
    terminal_reader = false;
}

static int copy_handles(struct record *r, aether_handle_t target) {
    uint32_t rights = AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER |
                      AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
    if (r->state) {
        int64_t handle = aether_duplicate_handle(r->state, target,
                                                 rights | AETHER_RIGHT_WRITE);
        if (handle < 0)
            return (int)handle;
        r->state = (aether_handle_t)handle;
    }
    if (r->guard) {
        int64_t handle = aether_duplicate_handle(
            r->guard, target, AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER);
        if (handle < 0) {
            if (!target && r->state)
                (void)aether_destroy_handle(r->state);
            return (int)handle;
        }
        r->guard = (aether_handle_t)handle;
    }
    if (r->data) {
        if (r->kind == IMAGE)
            rights |= AETHER_RIGHT_INSPECT;
        if (r->flags & O_ACCMODE)
            rights |= AETHER_RIGHT_WRITE;
        int64_t handle = aether_duplicate_handle(r->data, target, rights);
        if (handle < 0) {
            if (!target && r->state)
                (void)aether_destroy_handle(r->state);
            return (int)handle;
        }
        r->data = (aether_handle_t)handle;
    }
    return AETHER_OK;
}

static int duplicate(struct slot *s, int minimum, bool cloexec) {
    if (s->r.kind == QUEUE || s->r.kind == WATCH || s->signal)
        return port_error(ENOTSUP);
    if (minimum < 0)
        return port_error(EINVAL);
    struct record r = s->r;
    r.fd = minimum;
    r.flags = (r.flags & ~O_CLOEXEC) | (cloexec ? O_CLOEXEC : 0);
    int status = copy_handles(&r, 0);
    return status ? port_status(status) : install(r);
}

int dup(int fd) {
    struct slot *s = lookup(fd);
    return s ? duplicate(s, 0, false) : -1;
}

int dup2(int fd, int to) {
    struct slot *s = lookup(fd);
    if (!s || to < 0)
        return port_error(EBADF);
    if (fd == to)
        return fd;
    if (lookup(to))
        close(to);
    return duplicate(s, to, false);
}

int fcntl(int fd, int command, ...) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (command == F_GETFD)
        return (s->r.flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    if (command == F_GETFL)
        return s->r.flags & ~O_CLOEXEC;
    va_list ap;
    va_start(ap, command);
    int value = va_arg(ap, int);
    va_end(ap);
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        return duplicate(s, value, command == F_DUPFD_CLOEXEC);
    case F_SETFD:
        if ((s->r.kind == QUEUE || s->r.kind == WATCH || s->signal) &&
            !(value & FD_CLOEXEC))
            return port_error(ENOTSUP);
        s->r.flags =
            (s->r.flags & ~O_CLOEXEC) | ((value & FD_CLOEXEC) ? O_CLOEXEC : 0);
        return 0;
    case F_SETFL:
        s->r.flags = (s->r.flags & ~(O_APPEND | O_NONBLOCK)) |
                     (value & (O_APPEND | O_NONBLOCK));
        return 0;
    default:
        return port_error(EINVAL);
    }
}

int isatty(int fd) {
    struct slot *s = lookup(fd);
    return s && (s->r.kind == TERMINAL || terminal_pair(s));
}
char *ttyname(int fd) { return isatty(fd) ? "/dev/tty" : NULL; }

int tcgetattr(int fd, struct termios *attrs) {
    struct aether_pty *pty = terminal_pair(lookup(fd));
    if (pty) {
        ulock_lock(&pty->lock);
        memcpy(attrs, &pty->mode, sizeof(*attrs));
        ulock_unlock(&pty->lock);
        return 0;
    }
    if (!isatty(fd))
        return port_error(ENOTTY);
    if (connect_console())
        return -1;
    struct device_rpc rpc = {.method = TTY_DESCRIBE};
    if (port_status(device_control(&console, &rpc)))
        return -1;
    uint32_t mode = (uint32_t)rpc.arg[0];
    *attrs = (struct termios){
        .c_iflag = (mode & TTY_ICRNL) ? ICRNL : 0,
        .c_oflag = (mode & TTY_CRLF) ? OPOST | ONLCR : 0,
        .c_cflag = CS8,
        .c_lflag = ((mode & TTY_ECHO) ? ECHO : 0) |
                   ((mode & TTY_SIGNALS) ? ISIG : 0) |
                   ((mode & TTY_CANONICAL) ? ICANON : 0),
        .c_cc = {
            [VINTR] = 3, [VEOF] = 4, [VERASE] = 127, [VKILL] = 21, [VMIN] = 1}};
    return 0;
}

int tcsetattr(int fd, int action, const struct termios *attrs) {
    if (!isatty(fd))
        return port_error(ENOTTY);
    if (action != TCSANOW && action != TCSADRAIN && action != TCSAFLUSH)
        return port_error(EINVAL);
    if (!(attrs->c_lflag & ICANON) &&
        (attrs->c_cc[VMIN] != 1 || attrs->c_cc[VTIME]))
        return port_error(ENOTSUP);
    struct aether_pty *pty = terminal_pair(lookup(fd));
    if (pty)
        return port_pty_configure(pty, action, attrs);
    if (connect_console())
        return -1;
    if (action != TCSANOW &&
        port_status(device_control(&console,
                                   &(struct device_rpc){.method = TTY_FLUSH})))
        return -1;
    uint32_t mode = ((attrs->c_lflag & ECHO) ? TTY_ECHO : 0) |
                    ((attrs->c_lflag & ISIG) ? TTY_SIGNALS : 0) |
                    ((attrs->c_lflag & ICANON) ? TTY_CANONICAL : 0) |
                    ((attrs->c_iflag & ICRNL) ? TTY_ICRNL : 0);
    if ((attrs->c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR))
        mode |= TTY_CRLF;
    struct device_rpc rpc = {.method = TTY_CONFIGURE,
                             .arg = {mode, action == TCSAFLUSH}};
    if (port_status(device_control(&console, &rpc)))
        return -1;
    input_mode = mode;
    if (action == TCSAFLUSH) {
        void *span;
        size_t length;
        while (device_span(input, &span, &length) == AETHER_OK)
            device_advance(input, length);
    }
    return 0;
}

int tcflow(int fd, int action) {
    if (action != TCOON && action != TCOOFF)
        return port_error(EINVAL);
    struct aether_pty *pty = terminal_pair(lookup(fd));
    if (!pty)
        return port_error(isatty(fd) ? ENOTSUP : ENOTTY);
    ulock_lock(&pty->lock);
    pty->stopped = action == TCOOFF;
    ulock_unlock(&pty->lock);
    aether_ring_notify(&pty->changed);
    return 0;
}

int ioctl(int fd, unsigned long request, ...) {
    if (!isatty(fd) || (request != TIOCGWINSZ && request != TIOCSWINSZ))
        return port_error(ENOTTY);
    va_list ap;
    va_start(ap, request);
    struct winsize *size = va_arg(ap, struct winsize *);
    va_end(ap);
    struct aether_pty *pty = terminal_pair(lookup(fd));
    if (pty) {
        ulock_lock(&pty->lock);
        bool resized =
            request == TIOCSWINSZ && memcmp(&pty->size, size, sizeof(*size));
        if (resized) {
            memcpy(pty->size, size, sizeof(*size));
            pty->resized = true;
        } else if (request == TIOCGWINSZ) {
            memcpy(size, pty->size, sizeof(*size));
        }
        ulock_unlock(&pty->lock);
        if (resized)
            aether_ring_notify(&pty->changed);
        return 0;
    }
    if (request != TIOCGWINSZ)
        return port_error(ENOTTY);
    if (connect_console())
        return -1;
    struct device_rpc rpc = {.method = TTY_DESCRIBE};
    int status = device_control(&console, &rpc);
    if (!status)
        *size = (struct winsize){.ws_col = (unsigned short)rpc.arg[1],
                                 .ws_row = (unsigned short)rpc.arg[2]};
    return port_status(status);
}

static struct aether_output_binding stream_binding(const struct record *r) {
    if ((r->flags & O_ACCMODE) == (r->fd ? O_RDONLY : O_WRONLY))
        return (struct aether_output_binding){0};
    struct aether_output_binding binding = {
        .flags = ((r->flags & O_NONBLOCK) ? AETHER_OUTPUT_NONBLOCK : 0) |
                 ((r->flags & O_APPEND) ? AETHER_OUTPUT_APPEND : 0),
        .state = r->state,
        .data = r->data,
        .length = r->mapped,
        .inode = r->id};
    switch (r->kind) {
    case TERMINAL:
        binding.kind = AETHER_OUTPUT_CONSOLE;
        break;
    case PTY_SLAVE:
        binding.kind = AETHER_OUTPUT_PTY;
        break;
    case PIPE_SOURCE:
    case PIPE_SINK:
        binding.kind = AETHER_OUTPUT_PIPE;
        break;
    case REGULAR:
        binding.kind = AETHER_OUTPUT_FILE;
        break;
    case DISCARD:
    case ZERO:
        binding.kind = AETHER_OUTPUT_DISCARD;
        break;
    default:
        return (struct aether_output_binding){0};
    }
    return binding;
}

/* Only transferable handles cross exec. No pointers or process-local IPC
 * sessions are kept in the startup object. */
int64_t port_inherit(aether_handle_t target, void *context) {
    (void)context;
    size_t count = 0;
    for (struct slot *s = slots; s; s = s->next)
        if (!(s->r.flags & O_CLOEXEC))
            ++count;
    size_t path = strlen(cwd) + 1;
    if (count >
        (SIZE_MAX - sizeof(struct startup) - path) / sizeof(struct record))
        return AETHER_LIMIT;
    size_t bytes =
        sizeof(struct startup) + count * sizeof(struct record) + path;
    size_t children = port_child_count();
    if (children > (SIZE_MAX - bytes) / sizeof(aether_handle_t))
        return AETHER_LIMIT;
    bytes += children * sizeof(aether_handle_t);
    struct startup *args = calloc(1, bytes);
    if (!args)
        return AETHER_NO_MEMORY;
    *args = (struct startup){.io.output.version = AETHER_OUTPUT_STARTUP,
                             .io.version = AETHER_STDIO_STARTUP,
                             .io.extension = PORT_STARTUP,
                             .count = count,
                             .io.path_length = path,
                             .io.path_offset = bytes - path,
                             .parent = port_parent,
                             .group = port_group,
                             .children = children,
                             .reaped_ns = port_reaped_ns,
                             .mask = creation_mask};
    port_signal_save(&args->signals);
    size_t i = 0;
    int64_t result = AETHER_OK;
    for (struct slot *s = slots; s; s = s->next) {
        if (s->r.flags & O_CLOEXEC)
            continue;
        struct record *record = &args->descriptors[i++];
        *record = s->r;
        result = copy_handles(record, target);
        if (result)
            goto done;
        if (record->fd >= 0 && record->fd <= STDERR_FILENO) {
            args->io.guards[record->fd] = record->guard;
            if (record->fd == STDIN_FILENO)
                args->io.input = stream_binding(record);
            else
                args->io.output.streams[record->fd - 1] =
                    stream_binding(record);
        }
    }
    aether_handle_t *anchors = (void *)(args->descriptors + count);
    result = port_save_children(target, anchors);
    if (result)
        goto done;
    memcpy(anchors + children, cwd, path);
    result = aether_memory_create(bytes, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result >= 0) {
        aether_handle_t memory = (aether_handle_t)result;
        result = aether_memory_write(memory, 0, args, bytes);
        if (!result)
            result = aether_duplicate_handle(memory, target, AETHER_RIGHT_READ);
        (void)aether_destroy_handle(memory);
    }
done:
    free(args);
    return result;
}

static int install_streams(const struct aether_stdio_startup *io) {
    for (int fd = 0; fd <= STDERR_FILENO; ++fd) {
        const struct aether_output_binding *binding =
            fd ? &io->output.streams[fd - 1] : &io->input;
        struct record record = {.fd = fd,
                                .flags = fd ? O_WRONLY : O_RDONLY,
                                .id = binding->inode,
                                .state = binding->state,
                                .data = binding->data,
                                .mapped = binding->length,
                                .guard = io->guards[fd]};
        if (binding->flags & AETHER_OUTPUT_APPEND)
            record.flags |= O_APPEND;
        if (binding->flags & AETHER_OUTPUT_NONBLOCK)
            record.flags |= O_NONBLOCK;
        switch (binding->kind) {
        case AETHER_OUTPUT_CLOSED:
            continue;
        case AETHER_OUTPUT_CONSOLE:
            record.kind = TERMINAL;
            break;
        case AETHER_OUTPUT_DISCARD:
            record.kind = DISCARD;
            break;
        case AETHER_OUTPUT_PTY:
            record.kind = PTY_SLAVE;
            break;
        case AETHER_OUTPUT_PIPE:
            record.kind = fd ? PIPE_SINK : PIPE_SOURCE;
            break;
        case AETHER_OUTPUT_FILE:
            record.kind = REGULAR;
            break;
        default:
            return -1;
        }
        if ((record.state &&
             record.mapped < sizeof(struct aether_stream_state)) ||
            install(record) != fd)
            return -1;
    }
    return 0;
}

int port_io_init(const struct aether_bootstrap *boot) {
    if (!boot->startup) {
        cwd = strdup("/");
        if (!cwd)
            return -1;
        for (int fd = 0; fd <= 2; ++fd)
            if (install((struct record){.fd = fd,
                                        .kind = TERMINAL,
                                        .flags = fd ? O_WRONLY : O_RDONLY}) < 0)
                return -1;
        return 0;
    }
    struct startup header;
    if (aether_memory_read(boot->startup, 0, &header.io, sizeof(header.io)) ||
        header.io.output.version != AETHER_OUTPUT_STARTUP ||
        header.io.version != AETHER_STDIO_STARTUP || !header.io.path_length)
        return -1;
    size_t offset = sizeof(header.io);
    if (!header.io.extension) {
        if (install_streams(&header.io))
            return -1;
        goto directory;
    }
    if (header.io.extension != PORT_STARTUP ||
        aether_memory_read(boot->startup, 0, &header, sizeof(header)) ||
        header.count > (SIZE_MAX - sizeof(header)) / sizeof(struct record))
        return -1;
    port_parent = header.parent;
    port_group = header.group;
    port_reaped_ns = header.reaped_ns;
    port_signal_restore(&header.signals);
    creation_mask = header.mask;
    offset = sizeof(header);
    for (size_t i = 0; i < header.count; ++i) {
        struct record record;
        if (aether_memory_read(boot->startup, offset, &record,
                               sizeof(record)) ||
            record.fd < 0 ||
            (record.state &&
             record.mapped < sizeof(struct aether_stream_state)) ||
            install(record) != record.fd)
            return -1;
        offset += sizeof(record);
    }
    if (header.children > (SIZE_MAX - offset) / sizeof(aether_handle_t) ||
        port_restore_children(boot->startup, offset, header.children))
        return -1;
    offset += header.children * sizeof(aether_handle_t);
directory:
    cwd = malloc(header.io.path_length);
    if (!cwd ||
        aether_memory_read(boot->startup, offset, cwd, header.io.path_length) ||
        cwd[header.io.path_length - 1])
        return -1;
    (void)aether_destroy_handle(boot->startup);
    return 0;
}

int pipe(int *ends) { return pipe2(ends, 0); }

static int open_pair(int *ends, int flags, size_t length, enum kind reader,
                     enum kind writer, bool duplex) {
    int64_t memory = aether_memory_create_shared(length, AETHER_PROT_READ |
                                                             AETHER_PROT_WRITE);
    if (memory < 0)
        return port_status((int)memory);
    struct record rec = {.kind = reader,
                         .flags = (duplex ? O_RDWR : O_RDONLY) | flags,
                         .state = (aether_handle_t)memory,
                         .mapped = length};
    ends[0] = install(rec);
    if (ends[0] < 0)
        return -1;
    rec.kind = writer;
    rec.flags = (duplex ? O_RDWR : O_WRONLY) | flags;
    int result = copy_handles(&rec, 0);
    if (!result) {
        ends[1] = install(rec);
        if (ends[1] >= 0)
            return 0;
    }
    close(ends[0]);
    return result ? port_status(result) : -1;
}

int pipe2(int *ends, int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK))
        return port_error(EINVAL);
    return open_pair(ends, flags, AETHER_PAGE_SIZE + PIPE_CAPACITY, PIPE_SOURCE,
                     PIPE_SINK, false);
}

int openpty(int *master, int *slave, char *name, const struct termios *attrs,
            const struct winsize *size) {
    int ends[2];
    size_t length = page_length(sizeof(struct aether_pty) +
                                2 * sizeof(uint16_t) * PIPE_BUF);
    if (open_pair(ends, 0, length, PTY_MASTER, PTY_SLAVE, true))
        return -1;
    port_pty_init(terminal_pair(lookup(ends[0])), attrs, size);
    *master = ends[0];
    *slave = ends[1];
    if (name)
        strcpy(name, "/dev/tty");
    return 0;
}

static ssize_t pipe_transfer(struct slot *s, void *buffer, size_t length) {
    for (;;) {
        struct aether_futex_wait words[2];
        int64_t result =
            aether_pipe_transfer(s->shared, s->r.mapped, buffer, length,
                                 s->r.kind == PIPE_SINK, words);
        if (result == AETHER_CLOSED) {
            raise(SIGPIPE);
            return port_error(EPIPE);
        }
        if (result != AETHER_BUSY || (s->r.flags & O_NONBLOCK))
            return result < 0 ? port_status((int)result) : (ssize_t)result;
        int status = aether_futex_wait_many(words, 2,
                                            port_deadline(AETHER_WAIT_FOREVER));
        if (port_timer_check())
            return -1;
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT)
            return port_status(status);
    }
}

/* Shared counters and clock deadlines use the same wakeup word as streams.
 * A counter uses atomics only. Its writer never takes a peer-owned lock. */
struct counter {
    _Atomic uint32_t changed;
    _Atomic uint64_t count;
    _Atomic bool semaphore;
};
struct timer {
    _Atomic uint32_t changed;
    struct ulock lock;
    uint64_t deadline, interval;
    clockid_t clock;
};

static int counter_open(enum kind kind, int flags) {
    int64_t memory =
        aether_memory_create_shared(AETHER_PAGE_SIZE, PROT_READ | PROT_WRITE);
    if (memory < 0)
        return port_status((int)memory);
    return install((struct record){.kind = kind,
                                   .flags = O_CLOEXEC | flags,
                                   .state = (aether_handle_t)memory,
                                   .mapped = AETHER_PAGE_SIZE});
}

int port_event_create(bool semaphore, bool nonblock) {
    int fd = counter_open(EVENT, O_RDWR | (nonblock ? O_NONBLOCK : 0));
    if (fd >= 0) {
        struct counter *c = (void *)lookup(fd)->shared;
        atomic_init(&c->semaphore, semaphore);
    }
    return fd;
}

int port_event_import(aether_handle_t memory, size_t length) {
    if (length != AETHER_PAGE_SIZE) {
        (void)aether_destroy_handle(memory);
        return port_error(EPROTO);
    }
    return install((struct record){.kind = EVENT,
                                   .flags = O_CLOEXEC | O_RDWR | O_NONBLOCK,
                                   .state = memory,
                                   .mapped = length});
}

static ssize_t counter_transfer(struct slot *s, void *data, size_t size,
                                bool write) {
    if (size < sizeof(uint64_t))
        return port_error(EINVAL);
    struct counter *c = (void *)s->shared;
    uint64_t add = 0;
    if (write) {
        memcpy(&add, data, sizeof(add));
        if (add == UINT64_MAX)
            return port_error(EINVAL);
    }
    for (;;) {
        uint32_t observed = atomic_load(&c->changed);
        uint64_t old = atomic_load(&c->count);
        if (write ? old < UINT64_MAX - add : old > 0) {
            uint64_t take = atomic_load(&c->semaphore) ? 1 : old;
            uint64_t next = write ? old + add : old - take;
            if (!atomic_compare_exchange_weak(&c->count, &old, next))
                continue;
            if (!write)
                memcpy(data, &take, sizeof(take));
            aether_ring_notify(&c->changed);
            return sizeof(uint64_t);
        }
        if (s->r.flags & O_NONBLOCK)
            return port_error(EAGAIN);
        if (!(observed & AETHER_RING_WAITERS)) {
            (void)aether_ring_arm(&c->changed);
            continue;
        }
        int status = aether_futex_wait((uint32_t *)&c->changed, observed,
                                       AETHER_WAIT_FOREVER);
        if (status && status != AETHER_BUSY)
            return port_status(status);
    }
}

#define NS_PER_SEC UINT64_C(1000000000)
static struct timespec as_timespec(uint64_t ns) {
    return (struct timespec){(time_t)(ns / NS_PER_SEC),
                             (long)(ns % NS_PER_SEC)};
}

static bool as_ns(struct timespec value, uint64_t *ns) {
    if (value.tv_sec < 0 || (uint64_t)value.tv_nsec >= NS_PER_SEC ||
        (uint64_t)value.tv_sec > (UINT64_MAX - value.tv_nsec) / NS_PER_SEC)
        return false;
    *ns = (uint64_t)value.tv_sec * NS_PER_SEC + value.tv_nsec;
    return true;
}

int port_timer_create(int clock) {
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME)
        return port_error(EINVAL);
    int fd = counter_open(TIMER, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        struct timer *t = (void *)lookup(fd)->shared;
        t->clock = clock;
        ulock_init(&t->lock);
    }
    return fd;
}

static int timer_update(int fd, bool absolute, const struct itimerspec *value,
                        struct itimerspec *old) {
    struct slot *s = lookup(fd);
    if (!s || s->r.kind != TIMER)
        return port_error(EBADF);
    struct timer *t = (void *)s->shared;
    uint64_t when = 0, interval = 0;
    if (value && (!as_ns(value->it_value, &when) ||
                  !as_ns(value->it_interval, &interval)))
        return port_error(EINVAL);
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (when) {
        uint64_t base =
            absolute ? (uint64_t)aether_clock(t->clock == CLOCK_REALTIME
                                                  ? AETHER_CLOCK_REALTIME
                                                  : AETHER_CLOCK_MONOTONIC)
                     : 0;
        if (when < base)
            when = now;
        else if (__builtin_add_overflow(now, when - base, &when))
            return port_error(EOVERFLOW);
    }
    ulock_lock(&t->lock);
    if (old) {
        old->it_interval = as_timespec(t->interval);
        old->it_value = as_timespec(t->deadline > now ? t->deadline - now : 0);
    }
    if (value) {
        t->deadline = when;
        t->interval = interval;
    }
    ulock_unlock(&t->lock);
    if (value)
        aether_ring_notify(&t->changed);
    return 0;
}

int port_timer_set(int fd, bool absolute, const struct itimerspec *value,
                   struct itimerspec *old) {
    return value ? timer_update(fd, absolute, value, old) : port_error(EINVAL);
}

int port_timer_get(int fd, struct itimerspec *value) {
    return value ? timer_update(fd, false, NULL, value) : port_error(EINVAL);
}

static ssize_t timer_read(struct timer *t, void *data, size_t size) {
    if (size < sizeof(uint64_t))
        return port_error(EINVAL);
    ulock_lock(&t->lock);
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (!t->deadline || now < t->deadline) {
        ulock_unlock(&t->lock);
        return port_error(EAGAIN);
    }
    uint64_t elapsed = t->interval ? (now - t->deadline) / t->interval + 1 : 1;
    if (!t->interval || elapsed > (UINT64_MAX - t->deadline) / t->interval)
        t->deadline = 0;
    else
        t->deadline += elapsed * t->interval;
    ulock_unlock(&t->lock);
    memcpy(data, &elapsed, sizeof(elapsed));
    return sizeof(elapsed);
}

int port_watch_create(void) {
    return install((struct record){.kind = WATCH,
                                   .flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK});
}

enum watch_op { ADD, CHANGE, REMOVE };

static int edit_watch(int watch, int fd, enum watch_op op, short events,
                      void *data) {
    ulock_lock(&slots_lock);
    struct slot *group = *find(watch);
    struct slot *source = *find(fd);
    int error = 0;
    if (!group || group->r.fd != watch || group->r.kind != WATCH || !source ||
        source->r.fd != fd) {
        error = EBADF;
        goto out;
    }
    if (group == source) {
        error = ELOOP;
        goto out;
    }
    struct edge *e = source->watchers;
    while (e && e->watch != group)
        e = e->sibling;
    if (op == ADD) {
        if (e) {
            error = EEXIST;
            goto out;
        }
        e = calloc(1, sizeof(*e));
        if (!e) {
            error = ENOMEM;
            goto out;
        }
        e->watch = group;
        e->source = source;
        e->prev = &group->members;
        if ((e->next = *e->prev))
            e->next->prev = &e->next;
        *e->prev = e;
        e->back = &source->watchers;
        if ((e->sibling = *e->back))
            e->sibling->back = &e->sibling;
        *e->back = e;
    } else if (!e) {
        error = ENOENT;
        goto out;
    }
    if (op == REMOVE)
        remove_edge(e);
    else {
        e->event = (struct port_event){fd, events, data};
        aether_ring_notify(&group->revision);
    }
out:
    ulock_unlock(&slots_lock);
    return error ? port_error(error) : 0;
}

int port_watch_add(int watch, int fd, short events, void *data) {
    return edit_watch(watch, fd, ADD, events, data);
}
int port_watch_change(int watch, int fd, short events, void *data) {
    return edit_watch(watch, fd, CHANGE, events, data);
}
int port_watch_remove(int watch, int fd) {
    return edit_watch(watch, fd, REMOVE, 0, NULL);
}

/* A signal delivered by the native runtime is synchronous. The handler only
 * publishes to the counter. No process-wide signal thread is required. */
static void signal_counter(int number) {
    ulock_lock(&slots_lock);
    for (struct slot *s = slots; s; s = s->next) {
        if (s->signal != number)
            continue;
        struct counter *c = (void *)s->shared;
        atomic_fetch_add(&c->count, 1);
        aether_ring_notify(&c->changed);
    }
    ulock_unlock(&slots_lock);
}

int port_signal_open(int number) {
    int fd = port_event_create(false, true);
    if (fd < 0)
        return -1;
    struct slot *s = lookup(fd);
    ulock_lock(&slots_lock);
    int status = 0;
    for (struct slot *other = slots; other; other = other->next) {
        if (other->signal && other->signal == number) {
            status = port_error(EBUSY);
            break;
        }
    }
    if (!status)
        status =
            sigaction(number, &(struct sigaction){.sa_handler = signal_counter},
                      &s->previous);
    if (!status)
        s->signal = number;
    ulock_unlock(&slots_lock);
    if (status)
        close(fd);
    return status ? -1 : fd;
}

int port_signal_read(int fd, int *number) {
    struct slot *s = lookup(fd);
    if (!s || !s->signal)
        return port_error(EBADF);
    uint64_t count;
    if (counter_transfer(s, &count, sizeof(count), false) < 0)
        return -1;
    *number = s->signal;
    return 0;
}

/* Slot references prevent an editing thread from unmapping a futex under a
 * sleeper. A revision change wakes the waiter and rebuilds the snapshot. */
static int reserve_wait(struct wait_list *list, size_t count) {
    const size_t per_fd = DEVICE_WAIT_WORDS > 2 ? DEVICE_WAIT_WORDS : 2;
    if (count > INT_MAX ||
        count > SIZE_MAX / per_fd / sizeof(*list->words) / 2 ||
        count > SIZE_MAX / sizeof(*list->items) / 2)
        return port_error(EOVERFLOW);
    if (count <= list->capacity)
        return 0;
    size_t capacity = count * 2;
    struct wait_item *items = realloc(list->items, capacity * sizeof(*items));
    if (!items)
        return port_error(ENOMEM);
    list->items = items;
    struct aether_futex_wait *words =
        realloc(list->words, capacity * per_fd * sizeof(*words));
    if (!words)
        return port_error(ENOMEM);
    list->words = words;
    list->capacity = capacity;
    return 0;
}

static int append_wait(struct wait_list *list, struct slot *s,
                       struct port_event event, size_t parent) {
    if (reserve_wait(list, list->count + 1))
        return -1;
    struct wait_item *item = &list->items[list->count++];
    *item = (struct wait_item){.source = s,
                               .parent = parent,
                               .poll = {event.fd, event.events, 0},
                               .data = event.data};
    if (s)
        atomic_fetch_add_explicit(&s->references, 1, memory_order_relaxed);
    return 0;
}

static int gather(struct wait_list *list, struct pollfd *fds, size_t count) {
    if (reserve_wait(list, count))
        return -1;
    for (size_t i = 0; i < count; ++i) {
        fds[i].revents = 0;
        struct slot *s = fds[i].fd < 0 ? NULL : *find(fds[i].fd);
        if (s && s->r.fd != fds[i].fd)
            s = NULL;
        if (append_wait(list, s,
                        (struct port_event){fds[i].fd, fds[i].events, NULL},
                        SIZE_MAX))
            return -1;
    }
    for (size_t i = 0; i < list->count; ++i) {
        struct wait_item *item = &list->items[i];
        struct slot *s = item->source;
        if (!s || s->r.kind != WATCH || !(item->poll.events & POLLIN))
            continue;
        item->revision = aether_ring_arm(&s->revision);
        for (struct edge *e = s->members; e; e = e->next) {
            if (e->source->r.kind == WATCH) {
                for (size_t p = i; p != SIZE_MAX; p = list->items[p].parent)
                    if (list->items[p].source == e->source)
                        return port_error(ELOOP);
            }
            if (append_wait(list, e->source, e->event, i))
                return -1;
        }
    }
    return 0;
}

/* Sample each object after arming its wakeup. If a peer changes a
 * generation between the sample and the syscall, the wait will retry. */
static int wait_ready(struct wait_item *items, nfds_t count, uint64_t deadline,
                      struct aether_futex_wait *words,
                      struct uwait_set *queues) {
    for (;;) {
        uwait_reset(queues);
        uint64_t wake = deadline;
        int ready = 0;
        size_t n = 0;
        bool focused = false, contended = false;
        for (size_t i = 0; i < count; ++i) {
            struct pollfd *fd = &items[i].poll;
            fd->revents = 0;
            if (fd->fd < 0)
                continue;
            struct slot *s = items[i].source;
            if (!s)
                fd->revents = POLLNVAL;
            else if (s->r.kind == WATCH) {
                if (items[i].revision) {
                    words[n++] = (struct aether_futex_wait){
                        .address = (uintptr_t)&s->revision,
                        .expected = items[i].revision};
                    if (atomic_load(&s->revision) != items[i].revision)
                        fd->revents = POLLIN;
                }
            } else if (s->lane) {
                void *data;
                size_t bytes;
                short interest = s->lane->producer ? POLLOUT : POLLIN;
                if ((fd->events & interest) &&
                    !device_arm(s->lane, &words[n])) {
                    n += DEVICE_WAIT_WORDS;
                    int status = device_span(s->lane, &data, &bytes);
                    if (!status)
                        fd->revents |= interest;
                    else if (status != AETHER_BUSY)
                        fd->revents |=
                            status == AETHER_CLOSED ? POLLHUP : POLLERR;
                }
            } else if (s->r.kind == QUEUE) {
                uint64_t seq = aether_queue_sequence(s->mapping);
                int added = uwait_add(queues, s->queue, seq);
                if (added) {
                    if (focused) {
                        device_disarm(input);
                        release_focus();
                    }
                    return port_status(added);
                }
                if (aether_queue_pending(s->mapping))
                    fd->revents |= fd->events & POLLIN;
                else if (atomic_load(&s->mapping->closed))
                    fd->revents |= POLLHUP;
                if (s->channel)
                    fd->revents |=
                        port_channel_ready(s->channel, fd->events, &wake);
            } else if (s->r.kind == EVENT) {
                struct counter *c = (void *)s->shared;
                words[n++] = (struct aether_futex_wait){
                    .address = (uintptr_t)&c->changed,
                    .expected = aether_ring_arm(&c->changed)};
                uint64_t count = atomic_load(&c->count);
                if (count)
                    fd->revents |= fd->events & POLLIN;
                if (count < UINT64_MAX - 1)
                    fd->revents |= fd->events & POLLOUT;
            } else if (s->r.kind == TIMER) {
                struct timer *t = (void *)s->shared;
                words[n++] = (struct aether_futex_wait){
                    .address = (uintptr_t)&t->changed,
                    .expected = aether_ring_arm(&t->changed)};
                ulock_lock(&t->lock);
                if (t->deadline && (fd->events & POLLIN)) {
                    if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >=
                        t->deadline)
                        fd->revents |= POLLIN;
                    else if (t->deadline < wake)
                        wake = t->deadline;
                }
                ulock_unlock(&t->lock);
            } else if (s->r.kind == NETWORK) {
                struct aether_net_control request = {
                    .operation = AETHER_NET_STATUS, .socket = s->r.id};
                ulock_lock(&network_lock);
                int status = network.channel
                                 ? native_net_call(&network, &request, 0, 0, 0)
                                 : AETHER_BAD_HANDLE;
                ulock_unlock(&network_lock);
                if (status)
                    fd->revents |= POLLERR;
                else {
                    if (request.flags & AETHER_NET_READABLE)
                        fd->revents |= fd->events & POLLIN;
                    if (request.flags & AETHER_NET_WRITABLE)
                        fd->revents |= fd->events & POLLOUT;
                    if (request.flags & AETHER_NET_ERROR)
                        fd->revents |= POLLERR;
                    if (request.flags & AETHER_NET_HANGUP)
                        fd->revents |= POLLHUP;
                }
            } else if (terminal_pair(s)) {
                port_pty_arm(terminal_pair(s), s->r.kind == PTY_MASTER,
                             s->r.mapped, fd, &words[n]);
                n += 2;
            } else if (is_pipe(s)) {
                struct aether_stream_state *p = s->shared;
                words[n++] = (struct aether_futex_wait){
                    .address = (uintptr_t)&p->changed,
                    .expected = aether_ring_arm(&p->changed)};
                words[n++] = (struct aether_futex_wait){
                    .address = (uintptr_t)(s->r.kind == PIPE_SOURCE
                                               ? &p->write_closed
                                               : &p->read_closed)};
                ulock_lock(&p->lock);
                if (s->r.kind == PIPE_SOURCE) {
                    if (p->used)
                        fd->revents |= fd->events & POLLIN;
                    if (atomic_load(&p->write_closed))
                        fd->revents |= POLLHUP;
                } else if (atomic_load(&p->read_closed))
                    fd->revents |= POLLERR;
                else if (p->used < s->r.mapped - sizeof(*p))
                    fd->revents |= fd->events & POLLOUT;
                ulock_unlock(&p->lock);
            } else if (s->r.kind == TERMINAL) {
                fd->revents = fd->events & POLLOUT;
                if (fd->events & POLLIN) {
                    void *data;
                    size_t length;
                    if (connect_console())
                        fd->revents |= POLLERR;
                    else {
                        int status = device_span(input, &data, &length);
                        if (status == AETHER_BUSY && !focused) {
                            status = focus();
                            contended = status == AETHER_BUSY;
                            if (!status) {
                                focused = true;
                                device_arm(input, &words[n]);
                                n += DEVICE_WAIT_WORDS;
                                status = device_span(input, &data, &length);
                            }
                        }
                        if (status == AETHER_OK)
                            fd->revents |= POLLIN;
                        else if (status != AETHER_BUSY)
                            fd->revents |= POLLERR;
                    }
                }
            } else
                fd->revents = fd->events & (POLLIN | POLLOUT);
            if (fd->revents)
                ++ready;
        }
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        int status = AETHER_OK;
        if (!ready && now < deadline) {
            uint64_t until = port_deadline(wake);
            /* No futex can report that another session dropped focus. */
            if (contended && until > now + UINT64_C(10000000))
                until = now + UINT64_C(10000000);
            if (!n && !queues->count && until == AETHER_WAIT_FOREVER)
                until = now + UINT64_C(1000000000);
            status = aether_wait_sources(queues->entries, queues->count,
                                         n ? words : NULL, n, until);
        }
        if (n)
            for (size_t i = 0; i < count; ++i) {
                struct slot *s = items[i].source;
                if (s && s->lane)
                    device_disarm(s->lane);
            }
        if (focused) {
            device_disarm(input);
            release_focus();
        }
        if (ready || now >= deadline)
            return ready;
        if (port_timer_check())
            return -1;
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT)
            return port_status(status);
    }
}

static int collect(struct pollfd *fds, nfds_t count,
                   const struct timespec *timeout, port_watch_record_t record,
                   void *out, size_t capacity) {
    uint64_t deadline = AETHER_WAIT_FOREVER;
    if (timeout) {
        uint64_t duration, now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (!as_ns(*timeout, &duration))
            return port_error(EINVAL);
        if (duration < UINT64_MAX - now)
            deadline = now + duration;
    }
    if (count && !fds)
        return port_error(EFAULT);
    struct wait_list list = {0};
    struct slot *root = NULL;
    if (record) {
        ulock_lock(&slots_lock);
        root = *find(fds[0].fd);
        if (!root || root->r.fd != fds[0].fd || root->r.kind != WATCH) {
            ulock_unlock(&slots_lock);
            return port_error(EBADF);
        }
        atomic_fetch_add_explicit(&root->references, 1, memory_order_relaxed);
        list = root->cache;
        root->cache = (struct wait_list){0};
        ulock_unlock(&slots_lock);
    }
    int result;
    bool retry;
    do {
        retry = false;
        ulock_lock(&slots_lock);
        if (root && *find(fds[0].fd) != root)
            result = port_error(EBADF);
        else
            result = gather(&list, fds, count);
        ulock_unlock(&slots_lock);
        if (!result)
            result = wait_ready(list.items, list.count, deadline, list.words,
                                &list.queues);
        if (result >= 0) {
            for (size_t i = list.count; i; --i) {
                struct wait_item *item = &list.items[i - 1];
                struct slot *s = item->source;
                if (s && s->r.kind == WATCH && item->revision &&
                    atomic_load(&s->revision) != item->revision)
                    retry = true;
                if (item->parent != SIZE_MAX && item->poll.revents)
                    list.items[item->parent].poll.revents |= POLLIN;
            }
            result = 0;
            if (!retry && record) {
                /* Rotate the starting point when the caller's batch is full. */
                size_t n = 0;
                while (n + 1 < list.count && list.items[n + 1].parent == 0)
                    ++n;
                size_t start = n ? atomic_load(&root->cursor) % n : 0;
                for (size_t off = 0; off < n; ++off) {
                    size_t i = (start + off) % n;
                    struct wait_item *item = &list.items[i + 1];
                    if (!item->poll.revents)
                        continue;
                    record(out, result++,
                           &(struct port_event){
                               item->poll.fd, item->poll.revents, item->data});
                    if ((size_t)result == capacity) {
                        atomic_store(&root->cursor, i + 1);
                        break;
                    }
                }
            } else if (!retry) {
                for (size_t i = 0; i < count; ++i) {
                    fds[i].revents = list.items[i].poll.revents;
                    result += fds[i].revents != 0;
                }
            }
        }
        for (size_t i = 0; i < list.count; ++i)
            if (list.items[i].source)
                release(list.items[i].source);
        if (root && list.count && list.capacity / 4 > list.count) {
            clear_list(&list);
            list = (struct wait_list){0};
        }
        list.count = 0;
    } while (retry);
    if (root) {
        ulock_lock(&slots_lock);
        if (!root->cache.items) {
            root->cache = list;
            list = (struct wait_list){0};
        }
        ulock_unlock(&slots_lock);
        release(root);
    }
    clear_list(&list);
    return result;
}

int port_watch_wait(int watch, port_watch_record_t record, void *out,
                    size_t capacity, const struct timespec *timeout) {
    if (!capacity || !record)
        return port_error(EINVAL);
    struct pollfd source = {watch, POLLIN, 0};
    return collect(&source, 1, timeout, record, out, capacity);
}

int ppoll(struct pollfd *fds, nfds_t count, const struct timespec *timeout,
          const sigset_t *mask) {
    sigset_t old;
    if (mask)
        sigprocmask(SIG_SETMASK, mask, &old);
    int result = collect(fds, count, timeout, NULL, NULL, 0);
    if (mask)
        sigprocmask(SIG_SETMASK, &old, NULL);
    return result;
}

int poll(struct pollfd *fds, nfds_t count, int milliseconds) {
    struct timespec delay = {milliseconds / 1000,
                             (milliseconds % 1000) * 1000000L};
    return ppoll(fds, count, milliseconds < 0 ? NULL : &delay, NULL);
}

char *port_path(const char *path) {
    if (!path || !*path) {
        errno = ENOENT;
        return NULL;
    }
    if (*path == '/')
        return strdup(path);
    char *absolute;
    if (asprintf(&absolute, "%s%s%s", cwd, cwd[1] ? "/" : "", path) < 0)
        return NULL;
    return absolute;
}

static int resolve(const char *path, bool follow, struct tree_info *info) {
    if (!path)
        return port_error(EFAULT);
    char *absolute = port_path(path);
    if (!absolute)
        return -1;
    int status = tree_lookup(port_tree(), absolute, follow, info);
    free(absolute);
    return port_status(status);
}

static int directory_inode(int fd, uint64_t *inode);

static int resolve_at(int directory, const char *path, bool follow,
                      struct tree_info *info) {
    if (!path)
        return port_error(EFAULT);
    if (directory == AT_FDCWD || path[0] == '/')
        return resolve(path, follow, info);
    uint64_t inode;
    if (directory_inode(directory, &inode))
        return -1;
    return port_status(tree_lookup_at(port_tree(), inode, path, follow, info));
}

static int directory_inode(int fd, uint64_t *inode) {
    struct slot *slot = lookup(fd);
    if (!slot)
        return port_error(EBADF);
    if ((slot->r.kind != DIRECTORY && slot->r.kind != PATH) || !slot->r.id)
        return port_error(ENOTDIR);
    if (slot->r.kind == PATH) {
        struct tree_info info;
        if (port_status(tree_describe(port_tree(), slot->r.id, &info)))
            return -1;
        if ((info.mode & TREE_KIND) != TREE_DIRECTORY)
            return port_error(ENOTDIR);
    }
    *inode = slot->r.id;
    return 0;
}

mode_t umask(mode_t mask) {
    mode_t old = creation_mask;
    creation_mask = mask & 0777;
    return old;
}

int open(const char *path, int flags, ...) {
    if (!path)
        return port_error(EFAULT);
    struct record r = {.flags = flags};
    if (!strcmp(path, "/dev/zero")) {
        if (flags & O_DIRECTORY)
            return port_error(ENOTDIR);
        if ((flags & O_CREAT) && (flags & O_EXCL))
            return port_error(EEXIST);
        r.kind = ZERO;
        return install(r);
    }
    if (!strcmp(path, "/dev/tty") || !strcmp(path, "/dev/null")) {
        r.kind = !strcmp(path, "/dev/tty") ? TERMINAL : DISCARD;
        if (r.kind == TERMINAL) {
            for (struct slot *s = slots; s && s->r.fd <= 2; s = s->next) {
                if (s->r.kind != PTY_SLAVE)
                    continue;
                r = s->r;
                r.fd = 0;
                r.flags = flags;
                int status = copy_handles(&r, 0);
                if (status)
                    return port_status(status);
                break;
            }
        }
        return install(r);
    }
    struct tree_info info;
    if (resolve(path, !(flags & O_NOFOLLOW), &info)) {
        if (errno != ENOENT || !(flags & O_CREAT))
            return -1;
        va_list ap;
        va_start(ap, flags);
        unsigned mode = va_arg(ap, unsigned);
        va_end(ap);
        char *absolute = port_path(path);
        if (!absolute)
            return -1;
        int status =
            tree_create(port_tree(), absolute,
                        TREE_REGULAR | (mode & 0777 & ~creation_mask), &info);
        free(absolute);
        if (status)
            return port_status(status);
    } else if ((flags & O_CREAT) && (flags & O_EXCL))
        return port_error(EEXIST);
    bool writing = (flags & O_ACCMODE) != O_RDONLY;
    r.id = info.id;
    if (flags & O_PATH) {
        if ((flags & O_DIRECTORY) && (info.mode & TREE_KIND) != TREE_DIRECTORY)
            return port_error(ENOTDIR);
        r.kind = (info.mode & TREE_KIND) == TREE_DIRECTORY ? DIRECTORY : PATH;
        return install(r);
    }
    if ((info.mode & TREE_KIND) == TREE_DIRECTORY) {
        if (writing)
            return port_error(EISDIR);
        r.kind = DIRECTORY;
        return install(r);
    }
    if (flags & O_DIRECTORY)
        return port_error(ENOTDIR);
    if ((info.mode & TREE_KIND) == TREE_LINK)
        return port_error(ELOOP);
    struct device_session *tree = port_tree();
    int64_t data = tree_map(tree, r.id, writing);
    if (data < 0) {
        if ((flags & O_ACCMODE) != O_WRONLY || data != AETHER_DENIED)
            return port_status((int)data);
        int status = tree_access(tree, r.id, TREE_WRITE);
        if (status)
            return port_status(status);
        data = 0;
    }
    if (writing && (flags & O_TRUNC) &&
        port_status(tree_resize(tree, r.id, 0))) {
        if (data)
            (void)aether_destroy_handle((aether_handle_t)data);
        return -1;
    }
    int64_t state = aether_memory_create_shared(
        AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (state < 0) {
        if (data)
            (void)aether_destroy_handle((aether_handle_t)data);
        return port_status((int)state);
    }
    r.kind = REGULAR;
    r.data = (aether_handle_t)data;
    r.state = (aether_handle_t)state;
    r.mapped = AETHER_PAGE_SIZE;
    return install(r);
}

int openat(int directory, const char *path, int flags, ...) {
    if (!path)
        return port_error(EFAULT);
    if ((flags & O_PATH) && (flags & O_CREAT))
        return port_error(EINVAL);
    if (directory == AT_FDCWD || path[0] == '/') {
        if (!(flags & O_CREAT))
            return open(path, flags);
        va_list ap;
        va_start(ap, flags);
        unsigned mode = va_arg(ap, unsigned);
        va_end(ap);
        return open(path, flags, mode);
    }
    struct tree_info info;
    if (resolve_at(directory, path, !(flags & O_NOFOLLOW), &info)) {
        if (errno != ENOENT || !(flags & O_CREAT))
            return -1;
        va_list ap;
        va_start(ap, flags);
        unsigned mode = va_arg(ap, unsigned);
        va_end(ap);
        uint64_t inode;
        if (directory_inode(directory, &inode))
            return -1;
        int status = tree_create_at(
            port_tree(), inode, path,
            TREE_REGULAR | (mode & 0777 & ~creation_mask), &info);
        if (status)
            return port_status(status);
    } else if ((flags & O_CREAT) && (flags & O_EXCL))
        return port_error(EEXIST);
    struct record r = {.flags = flags, .id = info.id};
    bool writing = (flags & O_ACCMODE) != O_RDONLY;
    if (flags & O_PATH) {
        if ((flags & O_DIRECTORY) && (info.mode & TREE_KIND) != TREE_DIRECTORY)
            return port_error(ENOTDIR);
        r.kind = (info.mode & TREE_KIND) == TREE_DIRECTORY ? DIRECTORY : PATH;
        return install(r);
    }
    if ((info.mode & TREE_KIND) == TREE_DIRECTORY) {
        if (writing)
            return port_error(EISDIR);
        r.kind = DIRECTORY;
        return install(r);
    }
    if (flags & O_DIRECTORY)
        return port_error(ENOTDIR);
    if ((info.mode & TREE_KIND) == TREE_LINK)
        return port_error(ELOOP);
    int64_t data = tree_map(port_tree(), r.id, writing);
    if (data < 0) {
        if ((flags & O_ACCMODE) != O_WRONLY || data != AETHER_DENIED)
            return port_status((int)data);
        int status = tree_access(port_tree(), r.id, TREE_WRITE);
        if (status)
            return port_status(status);
        data = 0;
    }
    if (writing && (flags & O_TRUNC) &&
        port_status(tree_resize(port_tree(), r.id, 0))) {
        if (data)
            (void)aether_destroy_handle((aether_handle_t)data);
        return -1;
    }
    int64_t state = aether_memory_create_shared(
        AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (state < 0) {
        if (data)
            (void)aether_destroy_handle((aether_handle_t)data);
        return port_status((int)state);
    }
    r.kind = REGULAR;
    r.data = (aether_handle_t)data;
    r.state = (aether_handle_t)state;
    r.mapped = AETHER_PAGE_SIZE;
    return install(r);
}

static ssize_t transfer(struct slot *s, void *buffer, size_t bytes,
                        bool writing) {
    struct aether_stream_state *state = s->shared;
    ulock_lock(&state->lock);
    int64_t count = aether_tree_transfer(
        port_tree(), s->r.id, s->r.data, &state->offset, &s->view, &s->length,
        buffer, bytes, writing, (s->r.flags & O_APPEND) != 0,
        (s->r.flags & O_ACCMODE) != O_RDONLY);
    ulock_unlock(&state->lock);
    return count < 0 ? port_status((int)count) : (ssize_t)count;
}

ssize_t pread(int fd, void *buffer, size_t bytes, off_t offset) {
    struct slot *s = lookup(fd);
    if (!s || (s->r.flags & O_ACCMODE) == O_WRONLY)
        return port_error(EBADF);
    if (s->r.kind != MEMORY && s->r.kind != REGULAR)
        return port_error(ESPIPE);
    if (offset < 0)
        return port_error(EINVAL);
    struct stat info;
    if (fstat(fd, &info))
        return -1;
    if (offset >= info.st_size)
        return 0;
    if ((uint64_t)(info.st_size - offset) < bytes)
        bytes = (size_t)(info.st_size - offset);
    int status = aether_memory_read(s->r.data, (uint64_t)offset, buffer, bytes);
    return status ? port_status(status) : (ssize_t)bytes;
}

ssize_t pwrite(int fd, const void *buffer, size_t bytes, off_t offset) {
    struct slot *s = lookup(fd);
    if (!s || (s->r.flags & O_ACCMODE) == O_RDONLY)
        return port_error(EBADF);
    if (s->r.kind != MEMORY && s->r.kind != REGULAR)
        return port_error(ESPIPE);
    if (offset < 0)
        return port_error(EINVAL);
    int status =
        aether_memory_write(s->r.data, (uint64_t)offset, buffer, bytes);
    return status ? port_status(status) : (ssize_t)bytes;
}

ssize_t copy_file_range(int input, off_t *input_offset, int output,
                        off_t *output_offset, size_t length,
                        unsigned int flags) {
    if (flags)
        return port_error(EINVAL);
    off_t in = input_offset ? *input_offset : lseek(input, 0, SEEK_CUR);
    off_t out = output_offset ? *output_offset : lseek(output, 0, SEEK_CUR);
    if (in < 0 || out < 0)
        return -1;
    size_t chunk = length < 65536 ? length : 65536;
    unsigned char *buffer = malloc(chunk ? chunk : 1);
    if (!buffer)
        return port_error(ENOMEM);
    size_t copied = 0;
    while (copied < length) {
        size_t request = length - copied < chunk ? length - copied : chunk;
        ssize_t read_count = pread(input, buffer, request, in);
        if (read_count <= 0)
            break;
        ssize_t written = pwrite(output, buffer, (size_t)read_count, out);
        if (written < 0) {
            copied = copied ? copied : SIZE_MAX;
            break;
        }
        copied += (size_t)written;
        in += written;
        out += written;
        if (written != read_count)
            break;
    }
    free(buffer);
    if (copied == SIZE_MAX)
        return -1;
    if (input_offset)
        *input_offset = in;
    if (output_offset)
        *output_offset = out;
    return (ssize_t)copied;
}

int syncfs(int fd) { return fd < 0 ? port_error(EBADF) : 0; }

int sync_file_range(int fd, off_t offset, off_t length, unsigned int flags) {
    (void)offset;
    (void)length;
    (void)flags;
    return fd < 0 ? port_error(EBADF) : 0;
}

int fdatasync(int fd) { return fd < 0 ? port_error(EBADF) : 0; }

ssize_t read(int fd, void *buffer, size_t bytes) {
    struct slot *s = lookup(fd);
    if (!s || (s->r.flags & O_ACCMODE) == O_WRONLY)
        return port_error(EBADF);
    if (!bytes)
        return 0;
    if (s->r.kind == TERMINAL || s->r.kind == PTY_SLAVE)
        terminal_reader = true;
    switch (s->r.kind) {
    case PTY_MASTER:
    case PTY_SLAVE:
        return port_pty_transfer(terminal_pair(s), s->r.kind == PTY_MASTER,
                                 s->r.mapped, buffer, bytes, false, s->r.flags);
    case TERMINAL:
        return terminal_input(buffer, bytes, s->r.flags);
    case DISCARD:
        return 0;
    case ZERO:
        if (bytes > SSIZE_MAX)
            bytes = SSIZE_MAX;
        memset(buffer, 0, bytes);
        return (ssize_t)bytes;
    case NETWORK:
        return port_socket_transfer(fd, buffer, bytes, false, 0);
    case EVENT:
        return counter_transfer(s, buffer, bytes, false);
    case TIMER:
        return timer_read((void *)s->shared, buffer, bytes);
    case PIPE_SOURCE:
        return pipe_transfer(s, buffer, bytes);
    case REGULAR:
        return transfer(s, buffer, bytes, false);
    default:
        return port_error(EISDIR);
    }
}

ssize_t write(int fd, const void *buffer, size_t bytes) {
    struct slot *s = lookup(fd);
    if (!s || (s->r.flags & O_ACCMODE) == O_RDONLY)
        return port_error(EBADF);
    if (!bytes)
        return 0;
    switch (s->r.kind) {
    case PTY_MASTER:
    case PTY_SLAVE:
        return port_pty_transfer(terminal_pair(s), s->r.kind == PTY_MASTER,
                                 s->r.mapped, (void *)buffer, bytes, true,
                                 s->r.flags);
    case TERMINAL:
        return terminal_output(buffer, bytes);
    case DISCARD:
    case ZERO:
        return (ssize_t)bytes;
    case EVENT:
        return counter_transfer(s, (void *)buffer, bytes, true);
    case PIPE_SINK:
        return pipe_transfer(s, (void *)buffer, bytes);
    case REGULAR:
        return transfer(s, (void *)buffer, bytes, true);
    case NETWORK:
        return port_socket_transfer(fd, (void *)buffer, bytes, true, 0);
    default:
        return port_error(EBADF);
    }
}

off_t lseek(int fd, off_t offset, int whence) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (whence != SEEK_END && whence != SEEK_CUR && whence != SEEK_SET)
        return port_error(EINVAL);
    if (s->r.kind == ZERO || s->r.kind == DISCARD)
        return 0;
    if (s->r.kind != REGULAR)
        return port_error(ESPIPE);
    struct tree_info info;
    if (whence == SEEK_END &&
        port_status(tree_describe(port_tree(), s->r.id, &info)))
        return -1;
    ulock_lock(&s->shared->lock);
    off_t base = whence == SEEK_END   ? (off_t)info.size
                 : whence == SEEK_CUR ? (off_t)s->shared->offset
                                      : 0;
    if (__builtin_add_overflow(base, offset, &offset) || offset < 0)
        offset = port_error(EINVAL);
    else
        s->shared->offset = (uint64_t)offset;
    ulock_unlock(&s->shared->lock);
    return offset;
}

int ftruncate(int fd, off_t size) {
    struct slot *s = lookup(fd);
    if (!s || !(s->r.flags & O_ACCMODE))
        return port_error(EBADF);
    if (s->r.kind == MEMORY) {
        if (size <= 0 || (uint64_t)size > SIZE_MAX ||
            (uint64_t)size < s->r.mapped)
            return port_error(EINVAL);
        int status = aether_memory_resize(s->r.data, (size_t)size);
        if (!status)
            s->r.mapped = (size_t)size;
        return port_status(status);
    }
    if (s->r.kind != REGULAR || size < 0)
        return port_error(EINVAL);
    return port_status(tree_resize(port_tree(), s->r.id, (uint64_t)size));
}

int truncate(const char *path, off_t length) {
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    int result = ftruncate(fd, length);
    int saved = errno;
    if (close(fd) < 0 && !result)
        return -1;
    errno = saved;
    return result;
}

int fsync(int fd) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (s->r.kind != REGULAR)
        return port_error(EINVAL);
    ulock_lock(&s->shared->lock);
    int status = tree_flush(port_tree());
    ulock_unlock(&s->shared->lock);
    return port_status(status);
}

static void describe(struct stat *st, const struct tree_info *info) {
    *st = (struct stat){.st_ino = info->id,
                        .st_mode = info->mode,
                        .st_uid = info->owner.uid,
                        .st_gid = info->owner.gid,
                        .st_nlink = 1,
                        .st_size = (off_t)info->size,
                        .st_blksize = AETHER_PAGE_SIZE,
                        .st_blocks = (blkcnt_t)((info->size + 511) / 512)};
    st->st_mtime = st->st_atime = st->st_ctime = (time_t)info->modified;
}

static int path_info(const char *path, bool follow, struct stat *st) {
    if (!strcmp(path, "/dev/null") || !strcmp(path, "/dev/zero") ||
        !strcmp(path, "/dev/tty")) {
        *st = (struct stat){.st_mode = S_IFCHR | 0666, .st_nlink = 1};
        return 0;
    }
    struct tree_info info;
    if (resolve(path, follow, &info))
        return -1;
    describe(st, &info);
    return 0;
}
int stat(const char *path, struct stat *st) {
    return path_info(path, true, st);
}
int lstat(const char *path, struct stat *st) {
    return path_info(path, false, st);
}

int fstatat(int directory, const char *path, struct stat *st, int flags) {
    if (!st)
        return port_error(EFAULT);
    if (!path)
        return port_error(EFAULT);
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH))
        return port_error(EINVAL);
    if (!*path && (flags & AT_EMPTY_PATH)) {
        if (directory == AT_FDCWD)
            return stat(".", st);
        return fstat(directory, st);
    }
    struct tree_info info;
    if (resolve_at(directory, path, !(flags & AT_SYMLINK_NOFOLLOW), &info))
        return -1;
    describe(st, &info);
    return 0;
}

int statx(int directory, const char *path, int flags, unsigned int mask,
          struct statx *result) {
    const int allowed = AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH |
                        AT_STATX_SYNC_TYPE;
    if (!result || (flags & ~allowed) ||
        (flags & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE)
        return port_error(EINVAL);
    struct stat st;
    if (fstatat(directory, path, &st, flags & ~AT_STATX_SYNC_TYPE))
        return -1;
    *result = (struct statx){
        .stx_mask = STATX_BASIC_STATS,
        .stx_blksize = (uint32_t)st.st_blksize,
        .stx_nlink = (uint32_t)st.st_nlink,
        .stx_uid = (uint32_t)st.st_uid,
        .stx_gid = (uint32_t)st.st_gid,
        .stx_mode = (uint16_t)st.st_mode,
        .stx_ino = (uint64_t)st.st_ino,
        .stx_size = (uint64_t)st.st_size,
        .stx_blocks = (uint64_t)st.st_blocks,
        .stx_atime = {.tv_sec = st.st_atime},
        .stx_ctime = {.tv_sec = st.st_ctime},
        .stx_mtime = {.tv_sec = st.st_mtime},
    };
    if (st.st_ino && (mask & STATX_MNT_ID)) {
        uint64_t volume;
        int status =
            tree_query_volume(port_tree(), (uint64_t)st.st_ino, &volume, NULL);
        if (status)
            return port_status(status);
        result->stx_mnt_id = volume;
        result->stx_mask |= STATX_MNT_ID;
    }
    return 0;
}

static int fill_statfs(uint64_t inode, struct statfs *result) {
    struct aether_fs_space space;
    int status = tree_query_space(port_tree(), inode, &space);
    if (status)
        return port_status(status);
    *result = (struct statfs){
        .f_type = AETHER_SUPER_MAGIC,
        .f_bsize = (long)space.block_size,
        .f_blocks = (unsigned long)space.blocks,
        .f_bfree = (unsigned long)space.free_blocks,
        .f_bavail =
            (unsigned long)(space.free_blocks > space.reserved_blocks
                                ? space.free_blocks - space.reserved_blocks
                                : 0),
        .f_files = (unsigned long)space.inodes,
        .f_ffree = (unsigned long)space.free_inodes,
        .f_namelen = AETHER_FS_NAME_MAX,
        .f_frsize = (long)space.block_size,
    };
    return 0;
}

int fstatfs(int fd, struct statfs *result) {
    if (!result)
        return port_error(EFAULT);
    struct stat st;
    if (fstat(fd, &st))
        return -1;
    if (!st.st_ino)
        return port_error(ENOTSUP);
    return fill_statfs((uint64_t)st.st_ino, result);
}

int statfs(const char *path, struct statfs *result) {
    if (!result)
        return port_error(EFAULT);
    struct stat st;
    if (stat(path, &st))
        return -1;
    if (!st.st_ino)
        return port_error(ENOTSUP);
    return fill_statfs((uint64_t)st.st_ino, result);
}

static void copy_statvfs(const struct statfs *source,
                         struct statvfs *destination) {
    *destination = (struct statvfs){
        .f_bsize = (unsigned long)source->f_bsize,
        .f_frsize = (unsigned long)source->f_frsize,
        .f_blocks = (fsblkcnt_t)source->f_blocks,
        .f_bfree = (fsblkcnt_t)source->f_bfree,
        .f_bavail = (fsblkcnt_t)source->f_bavail,
        .f_files = (fsfilcnt_t)source->f_files,
        .f_ffree = (fsfilcnt_t)source->f_ffree,
        .f_favail = (fsfilcnt_t)source->f_ffree,
        .f_namemax = (unsigned long)source->f_namelen,
    };
}

int fstatvfs(int fd, struct statvfs *result) {
    if (!result)
        return port_error(EFAULT);
    struct statfs space;
    if (fstatfs(fd, &space))
        return -1;
    copy_statvfs(&space, result);
    return 0;
}

int statvfs(const char *path, struct statvfs *result) {
    if (!result)
        return port_error(EFAULT);
    struct statfs space;
    if (statfs(path, &space))
        return -1;
    copy_statvfs(&space, result);
    return 0;
}

int fstat(int fd, struct stat *st) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (is_memory(s)) {
        *st = (struct stat){.st_mode = S_IFREG | 0600,
                            .st_nlink = 1,
                            .st_size = (off_t)s->r.mapped,
                            .st_blksize = AETHER_PAGE_SIZE};
    } else if (s->r.id) {
        struct tree_info info;
        if (port_status(tree_describe(port_tree(), s->r.id, &info)))
            return -1;
        describe(st, &info);
    } else
        *st = (struct stat){.st_mode = (is_pipe(s) ? S_IFIFO : S_IFCHR) | 0666,
                            .st_nlink = 1,
                            .st_blksize = AETHER_PAGE_SIZE};
    return 0;
}
int access(const char *path, int mode) {
    if (mode & ~(R_OK | W_OK | X_OK))
        return port_error(EINVAL);
    struct stat st;
    if (stat(path, &st))
        return -1;
    return st.st_ino ? port_status(
                           tree_access(port_tree(), st.st_ino, (uint32_t)mode))
                     : ((mode & X_OK) ? port_error(EACCES) : 0);
}
int faccessat(int fd, const char *path, int mode, int flags) {
    if (!path)
        return port_error(EFAULT);
    if (mode & ~(R_OK | W_OK | X_OK))
        return port_error(EINVAL);
    if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return port_error(EINVAL);
    struct tree_info info;
    if (!*path && (flags & AT_EMPTY_PATH)) {
        struct stat st;
        if (fd == AT_FDCWD) {
            if (stat(".", &st))
                return -1;
        } else if (fstat(fd, &st))
            return -1;
        if (!st.st_ino)
            return (mode & X_OK) ? port_error(EACCES) : 0;
        return port_status(
            tree_access(port_tree(), (uint64_t)st.st_ino, (uint32_t)mode));
    }
    if (resolve_at(fd, path, !(flags & AT_SYMLINK_NOFOLLOW), &info))
        return -1;
    return port_status(tree_access(port_tree(), info.id, (uint32_t)mode));
}

int chmod(const char *path, mode_t mode) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return -1;
    return port_status(tree_set_mode(port_tree(), info.id, mode & 07777));
}

int fchmod(int fd, mode_t mode) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (!s->r.id)
        return port_error(ENOTSUP);
    return port_status(tree_set_mode(port_tree(), s->r.id, mode & 07777));
}

int fchmodat(int directory, const char *path, mode_t mode, int flags) {
    if (!path)
        return port_error(EFAULT);
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return port_error(EINVAL);
    struct tree_info info;
    if (!*path && (flags & AT_EMPTY_PATH)) {
        struct stat st;
        if (directory == AT_FDCWD) {
            if (stat(".", &st))
                return -1;
        } else if (fstat(directory, &st))
            return -1;
        if (!st.st_ino)
            return port_error(ENOTSUP);
        return port_status(
            tree_set_mode(port_tree(), (uint64_t)st.st_ino, mode & 07777));
    }
    if (resolve_at(directory, path, !(flags & AT_SYMLINK_NOFOLLOW), &info))
        return -1;
    return port_status(tree_set_mode(port_tree(), info.id, mode & 07777));
}

static int change_owner(const char *path, bool follow, uid_t uid, gid_t gid) {
    struct tree_info info;
    if (resolve(path, follow, &info))
        return -1;
    return port_status(tree_set_owner(port_tree(), info.id,
                                      (struct aether_identity){uid, gid}));
}

int chown(const char *path, uid_t uid, gid_t gid) {
    return change_owner(path, true, uid, gid);
}

int lchown(const char *path, uid_t uid, gid_t gid) {
    return change_owner(path, false, uid, gid);
}

int fchown(int fd, uid_t uid, gid_t gid) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (!s->r.id)
        return port_error(ENOTSUP);
    return port_status(tree_set_owner(port_tree(), s->r.id,
                                      (struct aether_identity){uid, gid}));
}

int fchownat(int directory, const char *path, uid_t uid, gid_t gid, int flags) {
    if (!path)
        return port_error(EFAULT);
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return port_error(EINVAL);
    struct tree_info info;
    if (!*path && (flags & AT_EMPTY_PATH)) {
        struct stat st;
        if (directory == AT_FDCWD) {
            if (stat(".", &st))
                return -1;
        } else if (fstat(directory, &st))
            return -1;
        if (!st.st_ino)
            return port_error(ENOTSUP);
        return port_status(tree_set_owner(port_tree(), (uint64_t)st.st_ino,
                                          (struct aether_identity){uid, gid}));
    }
    if (resolve_at(directory, path, !(flags & AT_SYMLINK_NOFOLLOW), &info))
        return -1;
    return port_status(tree_set_owner(port_tree(), info.id,
                                      (struct aether_identity){uid, gid}));
}

int mkdir(const char *path, mode_t mode) {
    char *name = port_path(path);
    if (!name)
        return -1;
    struct tree_info info;
    int status =
        tree_create(port_tree(), name,
                    TREE_DIRECTORY | (mode & 0777 & ~creation_mask), &info);
    free(name);
    return port_status(status);
}

int mkdirat(int directory, const char *path, mode_t mode) {
    if (!path)
        return port_error(EFAULT);
    if (directory == AT_FDCWD || path[0] == '/')
        return mkdir(path, mode);
    uint64_t inode;
    if (directory_inode(directory, &inode))
        return -1;
    struct tree_info info;
    return port_status(
        tree_create_at(port_tree(), inode, path,
                       TREE_DIRECTORY | (mode & 0777 & ~creation_mask), &info));
}

static int remove_path(const char *path, bool directory) {
    char *name = port_path(path);
    if (!name)
        return -1;
    int status = tree_remove(port_tree(), name, directory);
    free(name);
    return port_status(status);
}
int unlink(const char *path) { return remove_path(path, false); }
int rmdir(const char *path) { return remove_path(path, true); }

int symlinkat(const char *target, int directory, const char *path) {
    if (!target || !path)
        return port_error(EFAULT);
    if (directory == AT_FDCWD || path[0] == '/') {
        char *name = port_path(path);
        if (!name)
            return -1;
        int status = tree_symlink(port_tree(), target, name);
        free(name);
        return port_status(status);
    }
    uint64_t inode;
    if (directory_inode(directory, &inode))
        return -1;
    return port_status(tree_symlink_at(port_tree(), inode, target, path));
}

int symlink(const char *target, const char *path) {
    return symlinkat(target, AT_FDCWD, path);
}

int linkat(int old_directory, const char *old, int new_directory,
           const char *path, int flags) {
    (void)old_directory;
    (void)old;
    (void)new_directory;
    (void)path;
    if (flags & ~AT_SYMLINK_FOLLOW)
        return port_error(EINVAL);
    return port_error(ENOTSUP);
}

int link(const char *old, const char *path) {
    return linkat(AT_FDCWD, old, AT_FDCWD, path, 0);
}

int unlinkat(int directory, const char *path, int flags) {
    if (!path)
        return port_error(EFAULT);
    if (flags & ~AT_REMOVEDIR)
        return port_error(EINVAL);
    if (directory == AT_FDCWD || path[0] == '/')
        return remove_path(path, (flags & AT_REMOVEDIR) != 0);
    uint64_t inode;
    if (directory_inode(directory, &inode))
        return -1;
    return port_status(
        tree_remove_at(port_tree(), inode, path, (flags & AT_REMOVEDIR) != 0));
}
int remove(const char *path) {
    struct stat st;
    return lstat(path, &st) ? -1 : remove_path(path, S_ISDIR(st.st_mode));
}
int rename(const char *old, const char *path) {
    struct tree_info info;
    if (resolve(old, false, &info))
        return -1;
    char *name = port_path(path);
    if (!name)
        return -1;
    int status = tree_move(port_tree(), info.id, name);
    free(name);
    return port_status(status);
}

int renameat(int old_directory, const char *old, int new_directory,
             const char *path) {
    if (!old || !path)
        return port_error(EFAULT);
    struct tree_info info;
    if (resolve_at(old_directory, old, false, &info))
        return -1;
    uint64_t destination = 0;
    const char *name = path;
    char *absolute = NULL;
    if (new_directory == AT_FDCWD || path[0] == '/') {
        absolute = port_path(path);
        if (!absolute)
            return -1;
        name = absolute;
    } else if (directory_inode(new_directory, &destination))
        return -1;
    int status = tree_move_at(port_tree(), info.id, destination, name);
    free(absolute);
    return port_status(status);
}

int renameat2(int old_directory, const char *old, int new_directory,
              const char *path, unsigned int flags) {
    if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
        return port_error(EINVAL);
    if (flags & RENAME_EXCHANGE)
        return port_error(ENOTSUP);
    if (!old || !path)
        return port_error(EFAULT);
    struct tree_info info;
    if (resolve_at(old_directory, old, false, &info))
        return -1;
    uint64_t destination = 0;
    const char *name = path;
    char *absolute = NULL;
    if (new_directory == AT_FDCWD || path[0] == '/') {
        absolute = port_path(path);
        if (!absolute)
            return -1;
        name = absolute;
    } else if (directory_inode(new_directory, &destination)) {
        free(absolute);
        return -1;
    }
    uint32_t native_flags =
        flags & RENAME_NOREPLACE ? TREE_RENAME_NOREPLACE : 0;
    int status = tree_move_at_flags(port_tree(), info.id, destination, name,
                                    native_flags);
    free(absolute);
    return port_status(status);
}

ssize_t readlink(const char *path, char *buffer, size_t size) {
    return readlinkat(AT_FDCWD, path, buffer, size);
}

ssize_t readlinkat(int directory, const char *path, char *buffer, size_t size) {
    if (!path || (!buffer && size))
        return port_error(EFAULT);
    struct tree_info info;
    if (resolve_at(directory, path, false, &info))
        return -1;
    if (!S_ISLNK(info.mode))
        return port_error(EINVAL);
    if (size > info.size)
        size = (size_t)info.size;
    int64_t handle = tree_map(port_tree(), info.id, false);
    if (handle < 0)
        return port_status((int)handle);
    int status = aether_memory_read((aether_handle_t)handle, 0, buffer, size);
    (void)aether_destroy_handle((aether_handle_t)handle);
    return status ? port_status(status) : (ssize_t)size;
}

static long file_path_limit(int name, int saved_errno) {
    switch (name) {
    case _PC_NAME_MAX:
        return AETHER_FS_NAME_MAX;
    case _PC_PATH_MAX:
        /* Tree requests grow their path storage as needed. */
        errno = saved_errno;
        return -1;
    default:
        return port_error(EINVAL);
    }
}

long fpathconf(int fd, int name) {
    int saved_errno = errno;
    if (!lookup(fd))
        return port_error(EBADF);
    return file_path_limit(name, saved_errno);
}

long pathconf(const char *path, int name) {
    int saved_errno = errno;
    struct stat st;
    if (stat(path, &st))
        return -1;
    return file_path_limit(name, saved_errno);
}

char *getcwd(char *buffer, size_t size) {
    size_t length = strlen(cwd) + 1;
    if (!buffer && !size)
        size = length;
    if (size < length) {
        errno = ERANGE;
        return NULL;
    }
    if (!buffer)
        buffer = malloc(size);
    return buffer ? memcpy(buffer, cwd, length) : NULL;
}

int chdir(const char *path) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return -1;
    if (!S_ISDIR(info.mode))
        return port_error(ENOTDIR);
    char *absolute = port_path(path);
    if (!absolute)
        return -1;
    char *cursor = absolute + 1;
    size_t used = 1;
    char *part;
    while ((part = strsep(&cursor, "/"))) {
        if (!part[0] || !strcmp(part, "."))
            continue;
        if (!strcmp(part, "..")) {
            while (used > 1 && absolute[used - 1] != '/')
                --used;
            if (used > 1)
                --used;
            continue;
        }
        size_t length = strlen(part);
        if (used > 1)
            absolute[used++] = '/';
        memmove(absolute + used, part, length);
        used += length;
    }
    absolute[used] = 0;
    free(cwd);
    cwd = absolute;
    return 0;
}

int fchdir(int fd) {
    struct stat info;
    if (fstat(fd, &info))
        return -1;
    if (!S_ISDIR(info.st_mode))
        return port_error(ENOTDIR);
    return port_error(ENOTSUP);
}

int futimens(int fd, const struct timespec times[2]) {
    (void)fd;
    (void)times;
    return port_error(ENOTSUP);
}

int futimesat(int directory, const char *path, const struct timeval times[2]) {
    (void)directory;
    (void)path;
    (void)times;
    return port_error(ENOTSUP);
}

int lutimes(const char *path, const struct timeval times[2]) {
    (void)path;
    (void)times;
    return port_error(ENOTSUP);
}

char *realpath(const char *path, char *resolved) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return NULL;
    char *absolute = port_path(path);
    if (!absolute)
        return NULL;
    if (!resolved)
        return absolute;
    size_t length = strlen(absolute) + 1;
    memcpy(resolved, absolute, length);
    free(absolute);
    return resolved;
}

struct port_directory {
    uint64_t id, cursor;
    struct dirent *entry;
    int fd;
};
DIR *opendir(const char *path) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return NULL;
    if (!S_ISDIR(info.mode)) {
        errno = ENOTDIR;
        return NULL;
    }
    DIR *dir = calloc(1, sizeof(*dir));
    if (dir) {
        dir->id = info.id;
        dir->fd = -1;
    } else
        errno = ENOMEM;
    return dir;
}

DIR *fdopendir(int fd) {
    struct stat info;
    if (fstat(fd, &info))
        return NULL;
    if (!S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return NULL;
    }
    DIR *dir = calloc(1, sizeof(*dir));
    if (!dir) {
        errno = ENOMEM;
        return NULL;
    }
    dir->id = (uint64_t)info.st_ino;
    dir->fd = fd;
    return dir;
}

int dirfd(DIR *dir) {
    if (!dir)
        return port_error(EINVAL);
    if (dir->fd < 0)
        return port_error(ENOTSUP);
    return dir->fd;
}

struct dirent *readdir(DIR *dir) {
    char *name;
    struct tree_info info;
    int status = tree_child(port_tree(), dir->id, &dir->cursor, &name, &info);
    if (status) {
        if (status != AETHER_NOT_FOUND)
            port_status(status);
        return NULL;
    }
    size_t length = strlen(name) + 1;
    struct dirent *entry = realloc(dir->entry, sizeof(*entry) + length);
    if (!entry) {
        free(name);
        errno = ENOMEM;
        return NULL;
    }
    dir->entry = entry;
    entry->d_ino = info.id;
    entry->d_type = (unsigned char)((info.mode & S_IFMT) >> 12);
    memcpy(entry->d_name, name, length);
    free(name);
    return entry;
}

void rewinddir(DIR *dir) { dir->cursor = 0; }

long telldir(DIR *dir) { return dir ? (long)dir->cursor : -1; }

void seekdir(DIR *dir, long position) {
    if (dir && position >= 0)
        dir->cursor = (size_t)position;
}

int closedir(DIR *dir) {
    free(dir->entry);
    int status = dir->fd >= 0 ? close(dir->fd) : 0;
    free(dir);
    return status;
}

int alphasort(const struct dirent **a, const struct dirent **b) {
    return strcmp((*a)->d_name, (*b)->d_name);
}

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
           struct timeval *timeout) {
    (void)nfds;
    (void)readfds;
    (void)writefds;
    (void)exceptfds;
    (void)timeout;
    return port_error(ENOTSUP);
}

int scandir(const char *path, struct dirent ***entries,
            int (*select)(const struct dirent *),
            int (*compare)(const struct dirent **, const struct dirent **)) {
    DIR *dir = opendir(path);
    if (!dir)
        return -1;
    struct dirent **list = NULL;
    size_t count = 0, capacity = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno)
                goto error;
            break;
        }
        if (select && !select(entry))
            continue;
        if (count == INT_MAX) {
            errno = EOVERFLOW;
            goto error;
        }
        if (count == capacity) {
            size_t next = capacity + capacity / 2 + 1;
            struct dirent **grown = realloc(list, next * sizeof(*list));
            if (!grown) {
                errno = ENOMEM;
                goto error;
            }
            list = grown;
            capacity = next;
        }
        list[count++] = entry;
        dir->entry = NULL;
    }
    closedir(dir);
    if (compare && count > 1)
        qsort(list, count, sizeof(*list),
              (int (*)(const void *, const void *))compare);
    *entries = list;
    return (int)count;
error:
    while (count)
        free(list[--count]);
    free(list);
    closedir(dir);
    return -1;
}
