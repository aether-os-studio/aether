#include "port.h"
#include <aether/ambus.h>
#include <aether/packet.h>
#include <poll.h>
#include <port-ipc.h>
#include <unistd.h>

struct stream_cap {
    struct stream_cap *next;
    aether_handle_t memory, guard;
    uint64_t flags;
    size_t length;
};

/* An AMBUS registration handles only the initial exchange. Each peer then
 * has its own mapped queue and a single producer on the opposite side. */
struct port_channel {
    struct device_port port;
    aether_handle_t remote, incoming_guard, sent_guard;
    uint64_t peer, sent, received, probe, retry;
    char *name;
    struct {
        struct device_lane *input, *output;
        struct stream_cap *head, *tail;
        size_t offset, length;
        bool mapped;
        uint8_t bytes[AETHER_IPC_CONTROL_SIZE];
    } stream;
    bool closed;
};

static uint64_t now(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

static void drop(aether_handle_t handle) {
    if (handle)
        (void)aether_destroy_handle(handle);
}

static struct port_channel *channel_new(void) {
    struct port_channel *c = calloc(1, sizeof(*c));
    if (!c) {
        errno = ENOMEM;
        return NULL;
    }
    if (port_status(device_port_open(&c->port))) {
        free(c);
        return NULL;
    }
    return c;
}

void port_destroy_channel(struct port_channel *c) {
    if (c->name) {
        (void)ambus_unregister(aether_entry_bootstrap()->endpoint,
                               c->port.channel, c->name, 0);
        free(c->name);
    }
    if (c->remote) {
        if (!c->closed)
            (void)aether_channel_send(
                c->remote, &(struct aether_message){.cookie = c->sent});
        drop(c->remote);
    }
    drop(c->incoming_guard);
    device_lanes_close(&c->stream.input);
    device_lanes_close(&c->stream.output);
    while (c->stream.head) {
        struct stream_cap *cap = c->stream.head;
        c->stream.head = cap->next;
        drop(cap->memory);
        drop(cap->guard);
        free(cap);
    }
    device_port_close(&c->port);
    free(c);
}

static int finish(struct port_channel *c, int status) {
    int fd = status ? port_status(status) : port_install_channel(c, &c->port);
    if (fd < 0)
        port_destroy_channel(c);
    return fd;
}

static int receive_reply(struct device_port *port,
                         struct aether_completion *msg,
                         aether_handle_t *handle) {
    uint64_t deadline = now() + DEVICE_TIMEOUT_NS;
    for (;;) {
        int status = aether_queue_receive_ordered(port->queue, port->mapping,
                                                  AETHER_PACKET_CONNECT,
                                                  UINT64_MAX, msg, handle);
        if (status != AETHER_BUSY)
            return status;
        status = aether_queue_wait(port->queue, port->mapping, deadline);
        if (status && status != AETHER_BUSY)
            return status;
    }
}

/* Port names are relative to the session. The bus treats names as opaque
 * bytes, so a relative path cannot escape into the public registry. */
static int session_path(char *path, const char *name) {
    if (!name || !*name)
        return port_error(EINVAL);
    size_t prefix = sizeof(AMBUS_SESSION_PREFIX) - 1;
    size_t length = strnlen(name, AMBUS_NAME_SIZE - prefix);
    if (length == AMBUS_NAME_SIZE - prefix)
        return port_error(ENAMETOOLONG);
    memcpy(path, AMBUS_SESSION_PREFIX, prefix);
    memcpy(path + prefix, name, length + 1);
    return 0;
}

int port_listen(const char *relative) {
    char name[AMBUS_NAME_SIZE];
    if (session_path(name, relative))
        return -1;
    struct port_channel *c = channel_new();
    if (!c)
        return -1;
    int status = ambus_register(aether_entry_bootstrap()->endpoint,
                                c->port.channel, name, AETHER_PACKET_CONNECT);
    if (!status) {
        struct aether_completion msg;
        aether_handle_t handle = 0;
        status = receive_reply(&c->port, &msg, &handle);
        drop(handle);
        if (!status) {
            struct ambus_control reply;
            if (ambus_decode(&msg, &reply) ||
                reply.operation != AMBUS_REGISTER || strcmp(reply.name, name))
                status = AETHER_INVALID;
            else if (reply.status)
                status = reply.status;
            else if (!(c->name = strdup(name))) {
                (void)ambus_unregister(aether_entry_bootstrap()->endpoint,
                                       c->port.channel, name, 0);
                status = AETHER_NO_MEMORY;
            }
        }
    }
    return finish(c, status);
}

static int introduce(aether_handle_t destination, aether_handle_t channel) {
    return aether_channel_send(
        destination, &(struct aether_message){.capability = channel,
                                              .cookie = AETHER_PACKET_CONNECT,
                                              .rights = AETHER_RIGHT_WRITE});
}

static bool valid_peer(const struct aether_completion *message) {
    return message->cookie == AETHER_PACKET_CONNECT &&
           message->flags == AETHER_COMPLETION_CHANNEL &&
           message->control_length == 0 && message->sender_program;
}

int port_accept(int listener) {
    struct port_channel *server = port_get_channel(listener);
    if (!server || !server->name)
        return port_error(EBADF);
    struct aether_completion msg;
    aether_handle_t remote;
    int status = aether_queue_receive(server->port.queue, server->port.mapping,
                                      &msg, &remote);
    if (status)
        return port_status(status);
    if (!valid_peer(&msg)) {
        drop(remote);
        return port_error(EPROTO);
    }
    struct port_channel *c = channel_new();
    if (!c) {
        drop(remote);
        return -1;
    }
    c->remote = remote;
    c->peer = msg.sender_program;
    return finish(c, introduce(remote, c->port.channel));
}

int port_connect(const char *relative) {
    char name[AMBUS_NAME_SIZE];
    if (session_path(name, relative))
        return -1;
    struct port_channel *c = channel_new();
    if (!c)
        return -1;
    int64_t listener = ambus_resolve(aether_entry_bootstrap()->endpoint, name,
                                     DEVICE_TIMEOUT_NS);
    if (listener < 0)
        return finish(c, (int)listener);
    int status = introduce((aether_handle_t)listener, c->port.channel);
    drop((aether_handle_t)listener);
    if (!status) {
        struct aether_completion msg;
        status = receive_reply(&c->port, &msg, &c->remote);
        if (!status && !valid_peer(&msg))
            status = AETHER_INVALID;
        if (!status)
            c->peer = msg.sender_program;
    }
    return finish(c, status);
}

int port_pair(int ends[2]) {
    struct aether_program_info info;
    int status = aether_program_info(aether_entry_bootstrap()->self, &info);
    if (status)
        return port_status(status);
    struct port_channel *a = channel_new();
    if (!a)
        return -1;
    struct port_channel *b = channel_new();
    if (!b) {
        port_destroy_channel(a);
        return -1;
    }
    a->peer = b->peer = info.identifier;
    a->remote = b->port.channel;
    b->remote = a->port.channel;
    a->port.channel = b->port.channel = 0;
    ends[0] = finish(a, AETHER_OK);
    if (ends[0] < 0) {
        port_destroy_channel(b);
        return -1;
    }
    ends[1] = finish(b, AETHER_OK);
    if (ends[1] < 0) {
        close(ends[0]);
        return -1;
    }
    return 0;
}

uint64_t port_peer(int fd) {
    struct port_channel *c = port_get_channel(fd);
    return c ? c->peer : 0;
}

short port_channel_ready(struct port_channel *c, short events,
                         uint64_t *deadline) {
    if (!c->remote)
        return 0;
    uint64_t time = now();
    /* Detect a program that died before sending its final packet. */
    if (time >= c->probe) {
        c->probe = time + UINT64_C(1000000000);
        if (aether_channel_status(c->remote) == AETHER_CLOSED)
            c->closed = true;
    }
    short ready = c->stream.offset < c->stream.length ? events & POLLIN : 0;
    if (c->closed)
        return ready | POLLHUP;
    if (c->probe < *deadline)
        *deadline = c->probe;
    if (events & POLLOUT) {
        if (time >= c->retry)
            return ready | POLLOUT;
        if (c->retry < *deadline)
            *deadline = c->retry;
    }
    return ready;
}

static int send_message(struct port_channel *c, struct aether_message *msg) {
    if (c->closed)
        return port_error(EPIPE);
    msg->cookie |= c->sent;
    int status = aether_channel_send(c->remote, msg);
    if (status == AETHER_BUSY)
        c->retry = now() + UINT64_C(1000000);
    if (status)
        return port_status(status);
    c->sent_guard = 0;
    c->sent = (c->sent + 1) & AETHER_PACKET_SERIAL_MASK;
    c->retry = 0;
    return 0;
}

ssize_t port_send(int fd, const void *data, size_t size, int memory) {
    struct port_channel *c = port_get_channel(fd);
    if (!c || !c->remote)
        return port_error(EBADF);
    if (size > AETHER_IPC_CONTROL_SIZE || (!size && memory < 0))
        return port_error(EINVAL);
    struct aether_message msg = {.control_length = (uint32_t)size};
    if (size)
        memcpy(msg.control, data, size);
    if (memory >= 0) {
        struct device_cap cap;
        aether_handle_t guard;
        if (port_export(memory, &cap, &msg.cookie, &guard))
            return -1;
        /* A pipe's guard carries EOF across dup, forwarding and process
         * exit. Send it first and resume at the memory packet on EAGAIN. */
        if (guard && guard != c->sent_guard) {
            struct aether_message prefix = {.capability = guard,
                                            .cookie = AETHER_PACKET_PIPE,
                                            .rights = AETHER_RIGHT_TRANSFER |
                                                      AETHER_RIGHT_DUPLICATE};
            if (send_message(c, &prefix))
                return -1;
            c->sent_guard = guard;
        }
        msg.capability = cap.handle;
        msg.rights = cap.rights;
        msg.length = cap.length;
    }
    if (send_message(c, &msg))
        return -1;
    return (ssize_t)size;
}

static int receive_message(struct port_channel *c,
                           struct aether_completion *msg,
                           aether_handle_t *memory, aether_handle_t *guard) {
    for (;;) {
        int status = aether_queue_receive_ordered(
            c->port.queue, c->port.mapping, c->received,
            AETHER_PACKET_SERIAL_MASK, msg, memory);
        if (status == AETHER_BUSY && c->closed)
            return 0;
        if (status)
            return port_status(status);
        if (msg->sender_program != c->peer || msg->offset ||
            msg->length > SIZE_MAX ||
            (msg->flags && msg->flags != AETHER_COMPLETION_MEMORY &&
             msg->flags != AETHER_COMPLETION_GUARD) ||
            (msg->cookie & AETHER_PACKET_SERIAL_MASK) != c->received) {
            drop(*memory);
            return port_error(EPROTO);
        }
        c->received = (c->received + 1) & AETHER_PACKET_SERIAL_MASK;
        if (msg->flags == AETHER_COMPLETION_GUARD) {
            if ((msg->cookie & ~AETHER_PACKET_SERIAL_MASK) !=
                    AETHER_PACKET_PIPE ||
                msg->control_length) {
                drop(*memory);
                return port_error(EPROTO);
            }
            drop(c->incoming_guard);
            c->incoming_guard = *memory;
            continue;
        }
        *guard = c->incoming_guard;
        c->incoming_guard = 0;
        if (!*memory || !(msg->cookie & AETHER_PACKET_PIPE)) {
            drop(*guard);
            *guard = 0;
        }
        if (!*memory && !msg->control_length) {
            c->closed = true;
            return 0;
        }
        return 1;
    }
}

static int import_cap(aether_handle_t memory, size_t length, uint64_t flags,
                      aether_handle_t guard) {
    if (flags & AETHER_PACKET_PIPE)
        return port_pipe_import(memory, length, guard, flags);
    if (flags & AETHER_PACKET_EVENT)
        return port_event_import(memory, length);
    enum port_memory_type type = flags & AETHER_PACKET_IMAGE ? PORT_MEMORY_IMAGE
                                 : flags & AETHER_PACKET_READ_ONLY
                                     ? PORT_MEMORY_READ_ONLY
                                     : PORT_MEMORY_WRITABLE;
    return port_memory_import(memory, length, type);
}

int port_receive(int fd, struct port_packet *packet) {
    struct port_channel *c = port_get_channel(fd);
    if (!c || !c->remote)
        return port_error(EBADF);
    struct aether_completion msg;
    aether_handle_t memory, guard;
    int result = receive_message(c, &msg, &memory, &guard);
    if (result <= 0)
        return result;
    packet->fd = -1;
    packet->size = msg.control_length;
    if (memory) {
        packet->fd = import_cap(memory, (size_t)msg.length, msg.cookie, guard);
        if (packet->fd < 0)
            return -1;
    }
    memcpy(packet->data, msg.control, packet->size);
    return 1;
}

int port_stream_take_fd(int fd) {
    struct port_channel *c = port_get_channel(fd);
    if (!c || !c->remote)
        return port_error(EBADF);
    struct stream_cap *cap = c->stream.head;
    if (!cap)
        return port_error(EAGAIN);
    c->stream.head = cap->next;
    if (!cap->next)
        c->stream.tail = NULL;
    int result = import_cap(cap->memory, cap->length, cap->flags, cap->guard);
    free(cap);
    return result;
}

/* Inline packets and lane lengths share the same ordered queue. A new
 * mapping travels with the first packet using it. The consumer switches
 * only after draining every earlier packet, including partial reads. */
static int stream_next(struct port_channel *c) {
    struct aether_completion msg;
    aether_handle_t memory, guard;
    int result = receive_message(c, &msg, &memory, &guard);
    if (result <= 0)
        return result;

    uint64_t flags = msg.cookie & ~AETHER_PACKET_SERIAL_MASK;
    if (memory && !msg.control_length && !(flags & AETHER_PACKET_STREAM)) {
        struct stream_cap *cap = malloc(sizeof(*cap));
        if (!cap) {
            drop(guard);
            drop(memory);
            return port_error(ENOMEM);
        }
        *cap = (struct stream_cap){.memory = memory,
                                   .guard = guard,
                                   .flags = flags,
                                   .length = (size_t)msg.length};
        if (c->stream.tail)
            c->stream.tail->next = cap;
        else
            c->stream.head = cap;
        c->stream.tail = cap;
        return 1;
    } else if (!flags && !memory) {
        memcpy(c->stream.bytes, msg.control, msg.control_length);
        c->stream.length = msg.control_length;
        c->stream.mapped = false;
    } else {
        uint64_t length;
        drop(guard);
        if (flags != AETHER_PACKET_STREAM ||
            msg.control_length != sizeof(length)) {
            drop(memory);
            return port_error(EPROTO);
        }
        memcpy(&length, msg.control, sizeof(length));
        if (memory) {
            struct device_lane *input = NULL;
            result = msg.length <= AETHER_PAGE_SIZE
                         ? AETHER_INVALID
                         : device_lane_map(
                               &input, 0, DEVICE_FROM_DRIVER, true,
                               (size_t)msg.length - AETHER_PAGE_SIZE, memory);
            drop(memory);
            if (result)
                return port_status(result);
            device_lanes_close(&c->stream.input);
            c->stream.input = input;
        }
        size_t available;
        if (!length || device_available(c->stream.input, &available) ||
            length > available)
            return port_error(EPROTO);
        c->stream.length = (size_t)length;
        c->stream.mapped = true;
    }
    c->stream.offset = 0;
    return 1;
}

ssize_t port_stream_read(int fd, void *data, size_t size) {
    struct port_channel *c = port_get_channel(fd);
    if (!c || !c->remote)
        return port_error(EBADF);
    if (size > PTRDIFF_MAX)
        return port_error(EINVAL);
    size_t copied = 0;
    while (copied < size) {
        if (c->stream.offset == c->stream.length) {
            int ret = stream_next(c);
            if (ret <= 0)
                return copied ? (ssize_t)copied : ret;
            if (c->stream.offset == c->stream.length)
                continue;
        }
        size_t n = c->stream.length - c->stream.offset;
        if (n > size - copied)
            n = size - copied;
        uint8_t *dest = (uint8_t *)data + copied;
        if (c->stream.mapped) {
            void *source;
            size_t span;
            if (device_span(c->stream.input, &source, &span))
                return copied ? (ssize_t)copied : port_error(EPROTO);
            if (n > span)
                n = span;
            memcpy(dest, source, n);
            device_advance(c->stream.input, n);
        } else {
            memcpy(dest, c->stream.bytes + c->stream.offset, n);
        }
        copied += n;
        c->stream.offset += n;
    }
    return (ssize_t)copied;
}

static int stream_reserve(struct port_channel *c, size_t total,
                          struct aether_message *msg) {
    struct device_lane *output = c->stream.output;
    size_t available = 0;
    if (output) {
        int status = device_available(output, &available);
        if (status)
            return port_status(status);
        if (total <= available)
            return 0;
    }
    struct device_cap cap;
    struct device_lane *next = NULL;
    /* Reserve space for the write and at most one more of the same size.
     * A slow peer must not cause exponential growth of successive lanes. */
    size_t backlog = output ? output->capacity - available : 0;
    size_t minimum = total + (backlog < total ? backlog : total);
    int status =
        device_lane_create(&next, 0, DEVICE_FROM_DRIVER, minimum, &cap);
    if (status == AETHER_LIMIT && minimum > total)
        status = device_lane_create(&next, 0, DEVICE_FROM_DRIVER, total, &cap);
    if (status)
        return port_status(status);
    device_lanes_close(&c->stream.output);
    c->stream.output = next;
    msg->capability = cap.handle;
    msg->rights = cap.rights;
    msg->length = cap.length;
    return 0;
}

ssize_t port_stream_writev(int fd, const struct iovec *iov, int count) {
    struct port_channel *c = port_get_channel(fd);
    if (!c || !c->remote)
        return port_error(EBADF);
    if (count < 0)
        return port_error(EINVAL);
    size_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (iov[i].iov_len > PTRDIFF_MAX - total)
            return port_error(EINVAL);
        total += iov[i].iov_len;
    }
    if (!total)
        return 0;
    struct aether_message msg = {0};
    if (total <= sizeof(msg.control)) {
        for (int i = 0; i < count; ++i) {
            if (iov[i].iov_len) {
                memcpy(msg.control + msg.control_length, iov[i].iov_base,
                       iov[i].iov_len);
                msg.control_length += (uint32_t)iov[i].iov_len;
            }
        }
        return send_message(c, &msg) ? -1 : (ssize_t)total;
    }

    if (stream_reserve(c, total, &msg))
        return -1;
    struct device_lane *lane = c->stream.output;
    for (int i = 0; i < count; ++i) {
        const uint8_t *source = iov[i].iov_base;
        size_t remaining = iov[i].iov_len;
        while (remaining) {
            void *dest;
            size_t n;
            int status = device_span(lane, &dest, &n);
            if (status) {
                port_status(status);
                goto fail;
            }
            if (n > remaining)
                n = remaining;
            memcpy(dest, source, n);
            device_advance(lane, n);
            remaining -= n;
            source += n;
        }
    }
    uint64_t length = total;
    msg.cookie = AETHER_PACKET_STREAM;
    msg.control_length = sizeof(length);
    memcpy(msg.control, &length, sizeof(length));
    if (send_message(c, &msg))
        goto fail;
    drop(msg.capability);
    return (ssize_t)total;

fail:
    /* Bytes without a matching queue entry must never prefix a retry. */
    drop(msg.capability);
    device_lanes_close(&c->stream.output);
    return -1;
}
