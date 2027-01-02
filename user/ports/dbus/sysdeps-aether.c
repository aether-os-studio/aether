#include <config.h>
#include "dbus-credentials.h"
#include "dbus-internals.h"
#include "dbus-server-socket.h"
#include "dbus-string.h"
#include "dbus-transport-socket.h"
#include "transport.h"
#include <aether/lock.h>
#include <aether/syscall.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct endpoint {
    struct bus_stream stream;
    struct endpoint *next;
    int id;
    size_t refs;
};

static struct ulock lock = ULOCK_INITIALIZER;
static struct endpoint *endpoints;
static int serial;

static struct endpoint *find_endpoint(int id) {
    for (struct endpoint *ep = endpoints; ep; ep = ep->next)
        if (ep->id == id)
            return ep;
    return NULL;
}

static DBusSocket publish(struct endpoint *ep) {
    ulock_lock(&lock);
    do {
        serial = serial == INT_MAX ? 1 : serial + 1;
    } while (find_endpoint(serial));
    ep->id = serial;
    ep->refs = 1;
    ep->next = endpoints;
    endpoints = ep;
    ulock_unlock(&lock);
    return (DBusSocket){.fd = ep->id};
}

static void destroy(struct endpoint *ep) {
    bus_stream_close(&ep->stream);
    dbus_free(ep);
}

static int port_errno(int status) {
    switch (status) {
    case AETHER_BUSY:
        return EAGAIN;
    case AETHER_CLOSED:
        return EPIPE;
    case AETHER_BAD_HANDLE:
        return EBADF;
    case AETHER_DENIED:
        return EACCES;
    case AETHER_INVALID:
        return EINVAL;
    case AETHER_NOT_SUPPORTED:
        return ENOSYS;
    case AETHER_NO_MEMORY:
        return ENOMEM;
    case AETHER_NOT_FOUND:
        return ENOENT;
    case AETHER_EXISTS:
        return EADDRINUSE;
    case AETHER_LIMIT:
        return ENOSPC;
    case AETHER_TIMED_OUT:
        return ETIMEDOUT;
    case AETHER_INTERRUPTED:
        return EINTR;
    default:
        return EIO;
    }
}

static void set_error(DBusError *error, const char *operation, int status) {
    int code = port_errno(status);
    dbus_set_error(error, _dbus_error_from_errno(code), "%s: %s", operation,
                   strerror(code));
}

static unsigned flags_for(struct endpoint *ep, unsigned events, uint64_t now) {
    if (!ep)
        return _DBUS_POLLNVAL;
    unsigned flags = 0;
    struct bus_stream *stream = &ep->stream;
    bool readable = (events & _DBUS_POLLIN) && bus_stream_readable(stream);
    bool closed = bus_stream_closed(stream);
    if ((events & _DBUS_POLLIN) && (readable || closed))
        flags |= _DBUS_POLLIN;
    if ((events & _DBUS_POLLOUT) && stream->remote &&
        (closed || now >= stream->retry_at))
        flags |= _DBUS_POLLOUT;
    if (closed && !(flags & _DBUS_POLLIN))
        flags |= _DBUS_POLLHUP;
    return flags;
}

int _dbus_poll(DBusPollFD *fds, int count, int timeout) {
    struct aether_queue_wait *queues =
        dbus_new(struct aether_queue_wait, count);
    struct endpoint **refs = dbus_new(struct endpoint *, count);
    if (count && (!queues || !refs)) {
        dbus_free(queues);
        dbus_free(refs);
        errno = ENOMEM;
        return -1;
    }
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t deadline =
        timeout < 0 ? UINT64_MAX : now + (uint64_t)timeout * 1000000;
    int ready;
    for (;;) {
        ready = 0;
        size_t used = 0;
        uint64_t wake = deadline;
        ulock_lock(&lock);
        for (int i = 0; i < count; ++i) {
            if (fds[i].fd < 0) {
                fds[i].revents = 0;
                continue;
            }
            struct endpoint *ep = find_endpoint(fds[i].fd);
            if (ep) {
                struct bus_stream *stream = &ep->stream;
                size_t j = 0;
                while (j < used && refs[j] != ep)
                    ++j;
                if (j == used) {
                    queues[used] = (struct aether_queue_wait){
                        .queue = stream->port.queue,
                        .sequence =
                            aether_queue_sequence(stream->port.mapping)};
                    refs[used++] = ep;
                    ++ep->refs;
                }
                if ((fds[i].events & _DBUS_POLLOUT) && stream->retry_at > now &&
                    stream->retry_at < wake)
                    wake = stream->retry_at;
                // A peer exit can close its receive queue without publishing
                // EOF.
                if (stream->remote && now + 100000000 < wake)
                    wake = now + 100000000;
            }
            fds[i].revents = flags_for(ep, fds[i].events, now);
            ready += fds[i].revents != 0;
        }
        ulock_unlock(&lock);
        int status = AETHER_OK;
        if (!ready && now < deadline)
            status = aether_wait_queues(queues, used, wake);
        ulock_lock(&lock);
        for (size_t i = 0; i < used; ++i)
            if (!--refs[i]->refs)
                destroy(refs[i]);
        ulock_unlock(&lock);
        if (ready || now >= deadline)
            break;
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT &&
            status != AETHER_CLOSED) {
            errno = port_errno(status);
            ready = -1;
            break;
        }
        now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    }
    dbus_free(queues);
    dbus_free(refs);
    return ready;
}

dbus_bool_t _dbus_close_socket(DBusSocket *socket, DBusError *error) {
    (void)error;
    ulock_lock(&lock);
    struct endpoint **slot = &endpoints;
    while (*slot && (*slot)->id != socket->fd)
        slot = &(*slot)->next;
    if (*slot) {
        struct endpoint *ep = *slot;
        *slot = ep->next;
        (void)aether_channel_close(ep->stream.port.channel);
        if (!--ep->refs)
            destroy(ep);
    }
    _dbus_socket_invalidate(socket);
    ulock_unlock(&lock);
    return TRUE;
}

DBusSocket _dbus_accept(DBusSocket socket) {
    struct endpoint *ep = dbus_new0(struct endpoint, 1);
    if (!ep) {
        errno = ENOMEM;
        return _dbus_socket_get_invalid();
    }
    ulock_lock(&lock);
    struct endpoint *listener = find_endpoint(socket.fd);
    int status = listener ? bus_stream_accept(&listener->stream, &ep->stream)
                          : AETHER_BAD_HANDLE;
    ulock_unlock(&lock);
    if (!status)
        return publish(ep);
    destroy(ep);
    errno = port_errno(status == AETHER_INVALID || status == AETHER_DENIED
                           ? AETHER_BUSY
                           : status);
    return _dbus_socket_get_invalid();
}

static int64_t read_data(DBusSocket socket, void *data, size_t size) {
    ulock_lock(&lock);
    struct endpoint *ep = find_endpoint(socket.fd);
    int64_t result =
        ep ? bus_stream_read(&ep->stream, data, size) : AETHER_BAD_HANDLE;
    ulock_unlock(&lock);
    if (result < 0) {
        errno = port_errno((int)result);
        return -1;
    }
    return result;
}

static int64_t write_data(DBusSocket socket, const void *first,
                          size_t first_size, const void *second,
                          size_t second_size) {
    ulock_lock(&lock);
    struct endpoint *ep = find_endpoint(socket.fd);
    int64_t result = ep ? bus_stream_write(&ep->stream, first, first_size,
                                           second, second_size)
                        : AETHER_BAD_HANDLE;
    ulock_unlock(&lock);
    if (result < 0) {
        errno = port_errno((int)result);
        return -1;
    }
    return result;
}

int _dbus_read_socket(DBusSocket socket, DBusString *buffer, int count) {
    int start = _dbus_string_get_length(buffer);
    if (!_dbus_string_lengthen(buffer, count)) {
        errno = ENOMEM;
        return -1;
    }
    int result = (int)read_data(
        socket, _dbus_string_get_data_len(buffer, start, count), count);
    _dbus_string_set_length(buffer, start + (result > 0 ? result : 0));
    return result;
}

int _dbus_write_socket_two(DBusSocket socket, const DBusString *first,
                           int first_offset, int first_size,
                           const DBusString *second, int second_offset,
                           int second_size) {
    const char *a =
        _dbus_string_get_const_data_len(first, first_offset, first_size);
    const char *b = second ? _dbus_string_get_const_data_len(
                                 second, second_offset, second_size)
                           : NULL;
    return (int)write_data(socket, a, first_size, b, second ? second_size : 0);
}

int _dbus_write_socket(DBusSocket socket, const DBusString *buffer, int start,
                       int count) {
    return _dbus_write_socket_two(socket, buffer, start, count, NULL, 0, 0);
}

dbus_bool_t _dbus_read_credentials_socket(DBusSocket socket,
                                          DBusCredentials *credentials,
                                          DBusError *error) {
    unsigned char zero;
    if (read_data(socket, &zero, 1) != 1 || zero != 0) {
        dbus_set_error_const(error, DBUS_ERROR_FAILED,
                             "Cannot read the D-Bus authentication byte");
        return FALSE;
    }
    ulock_lock(&lock);
    struct endpoint *ep = find_endpoint(socket.fd);
    if (!ep) {
        ulock_unlock(&lock);
        dbus_set_error_const(error, DBUS_ERROR_DISCONNECTED, NULL);
        return FALSE;
    }
    uint64_t program = ep->stream.program;
    struct aether_identity identity = ep->stream.identity;
    ulock_unlock(&lock);
    dbus_gid_t *gid = dbus_new(dbus_gid_t, 1);
    if (!gid || !_dbus_credentials_add_pid(credentials, program) ||
        !_dbus_credentials_add_unix_uid(credentials, identity.uid)) {
        dbus_free(gid);
        _DBUS_SET_OOM(error);
        return FALSE;
    }
    *gid = identity.gid;
    _dbus_credentials_take_unix_gids(credentials, gid, 1);
    return TRUE;
}

dbus_bool_t _dbus_send_credentials_socket(DBusSocket socket, DBusError *error) {
    const unsigned char zero = 0;
    if (write_data(socket, &zero, 1, NULL, 0) == 1)
        return TRUE;
    dbus_set_error(error, _dbus_error_from_errno(errno),
                   "Cannot write the D-Bus authentication byte: %s",
                   strerror(errno));
    return FALSE;
}

dbus_bool_t _dbus_set_socket_nonblocking(DBusSocket socket, DBusError *error) {
    (void)socket;
    (void)error;
    return TRUE;
}

dbus_bool_t _dbus_socket_can_pass_unix_fd(DBusSocket socket) {
    (void)socket;
    return FALSE;
}

dbus_bool_t _dbus_socketpair(DBusSocket *first, DBusSocket *second,
                             dbus_bool_t blocking, DBusError *error) {
    _dbus_assert(!blocking);
    struct endpoint *left = dbus_new0(struct endpoint, 1);
    struct endpoint *right = dbus_new0(struct endpoint, 1);
    int status = left && right ? bus_stream_pair(&left->stream, &right->stream)
                               : AETHER_NO_MEMORY;
    if (status) {
        if (left)
            destroy(left);
        if (right)
            destroy(right);
        set_error(error, "Create D-Bus wakeup channels", status);
        return FALSE;
    }
    *first = publish(left);
    *second = publish(right);
    return TRUE;
}

static bool append_address(DBusString *address, const char *name) {
    char *escaped = dbus_address_escape_value(name);
    bool result = escaped && _dbus_string_append(address, "aether:name=") &&
                  _dbus_string_append(address, escaped);
    dbus_free(escaped);
    return result;
}

static DBusSocket open_endpoint(const char *name, bool listener,
                                DBusError *error) {
    struct endpoint *ep = dbus_new0(struct endpoint, 1);
    int status = !ep        ? AETHER_NO_MEMORY
                 : listener ? bus_stream_listen(&ep->stream, name)
                            : bus_stream_connect(&ep->stream, name);
    if (!status)
        return publish(ep);
    if (ep)
        destroy(ep);
    set_error(error,
              listener ? "Register D-Bus service" : "Connect to D-Bus service",
              status);
    return _dbus_socket_get_invalid();
}

DBusTransportOpenResult _dbus_transport_open_platform_specific(
    DBusAddressEntry *entry, DBusTransport **output, DBusError *error) {
    if (strcmp(dbus_address_entry_get_method(entry), "aether"))
        return DBUS_TRANSPORT_OPEN_NOT_HANDLED;
    *output = NULL;
    const char *name = dbus_address_entry_get_value(entry, "name");
    if (!name || !*name) {
        _dbus_set_bad_address(error, "aether", "name", NULL);
        return DBUS_TRANSPORT_OPEN_BAD_ADDRESS;
    }
    DBusString address;
    if (!_dbus_string_init(&address)) {
        _DBUS_SET_OOM(error);
        return DBUS_TRANSPORT_OPEN_DID_NOT_CONNECT;
    }
    if (append_address(&address, name)) {
        DBusSocket socket = open_endpoint(name, false, error);
        if (_dbus_socket_is_valid(socket)) {
            *output = _dbus_transport_new_for_socket(socket, NULL, &address);
            if (!*output)
                _dbus_close_socket(&socket, NULL);
        }
    }
    _dbus_string_free(&address);
    if (*output)
        return DBUS_TRANSPORT_OPEN_OK;
    if (!dbus_error_is_set(error))
        _DBUS_SET_OOM(error);
    return DBUS_TRANSPORT_OPEN_DID_NOT_CONNECT;
}

DBusServerListenResult
_dbus_server_listen_platform_specific(DBusAddressEntry *entry,
                                      DBusServer **output, DBusError *error) {
    if (strcmp(dbus_address_entry_get_method(entry), "aether"))
        return DBUS_SERVER_LISTEN_NOT_HANDLED;
    *output = NULL;
    const char *name = dbus_address_entry_get_value(entry, "name");
    if (!name || !*name) {
        _dbus_set_bad_address(error, "aether", "name", NULL);
        return DBUS_SERVER_LISTEN_BAD_ADDRESS;
    }
    DBusString address;
    if (!_dbus_string_init(&address)) {
        _DBUS_SET_OOM(error);
        return DBUS_SERVER_LISTEN_DID_NOT_CONNECT;
    }
    if (append_address(&address, name)) {
        DBusSocket socket = open_endpoint(name, true, error);
        if (_dbus_socket_is_valid(socket)) {
            *output =
                _dbus_server_new_for_socket(&socket, 1, &address, NULL, error);
            if (!*output)
                _dbus_close_socket(&socket, NULL);
        }
    }
    _dbus_string_free(&address);
    if (*output)
        return DBUS_SERVER_LISTEN_OK;
    if (!dbus_error_is_set(error))
        _DBUS_SET_OOM(error);
    return DBUS_SERVER_LISTEN_DID_NOT_CONNECT;
}
