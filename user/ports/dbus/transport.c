#include "transport.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/format.h>
#include <aether/packet.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <string.h>

#define BUS_INTRODUCE_PROCESS (AETHER_PACKET_CONNECT + 1)

static void drop(aether_handle_t handle) {
    if (handle)
        (void)aether_destroy_handle(handle);
}

static uint64_t deadline(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
}

static int wait_message(struct device_port *port, uint64_t until,
                        struct aether_completion *message,
                        aether_handle_t *capability) {
    for (;;) {
        int result = aether_queue_receive(port->queue, port->mapping, message,
                                          capability);
        if (result != AETHER_BUSY)
            return result;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= until)
            return AETHER_TIMED_OUT;
        result = aether_queue_wait(port->queue, port->mapping, until);
        if (result && result != AETHER_BUSY && result != AETHER_INTERRUPTED)
            return result;
    }
}

static int route_name(char route[AMBUS_NAME_SIZE], const char *name) {
    struct aether_program_info self;
    int status = aether_program_info(AETHER_CURRENT_THREAD, &self);
    if (status)
        return status;
    if (!name || !*name)
        return AETHER_INVALID;
    int length =
        usnprintf(route, AMBUS_NAME_SIZE, AMBUS_USER_PREFIX "%u/dbus/%s",
                  self.identity.uid, name);
    return length < 0 || length >= AMBUS_NAME_SIZE ? AETHER_LIMIT : AETHER_OK;
}

static int introduce(aether_handle_t remote, aether_handle_t channel) {
    return aether_channel_send(
        remote, &(struct aether_message){.capability = channel,
                                         .cookie = AETHER_PACKET_CONNECT,
                                         .rights = AETHER_RIGHT_WRITE});
}

static int send_process(struct bus_stream *stream) {
    return aether_channel_send(
        stream->remote,
        &(struct aether_message){.capability = aether_entry_bootstrap()->self,
                                 .cookie = BUS_INTRODUCE_PROCESS,
                                 .rights = AETHER_RIGHT_INSPECT |
                                           AETHER_RIGHT_GROUP});
}

static int adopt(struct bus_stream *stream,
                 const struct aether_completion *message,
                 aether_handle_t remote) {
    struct aether_program_info self;
    int status = aether_program_info(AETHER_CURRENT_THREAD, &self);
    if (status)
        return status;
    if (!remote || message->flags != AETHER_COMPLETION_CHANNEL ||
        message->cookie != AETHER_PACKET_CONNECT || message->control_length ||
        !message->sender_program)
        return AETHER_INVALID;
    if (message->sender_identity.uid != self.identity.uid)
        return AETHER_DENIED;
    stream->remote = remote;
    stream->program = message->sender_program;
    stream->identity = message->sender_identity;
    stream->await_process = true;
    return AETHER_OK;
}

int bus_stream_listen(struct bus_stream *stream, const char *name) {
    char route[AMBUS_NAME_SIZE];
    int status = route_name(route, name);
    if (!status)
        status = device_port_open(&stream->port);
    if (status)
        return status;
    status = ambus_register(aether_entry_bootstrap()->endpoint,
                            stream->port.channel, route, 0);
    uint64_t until = deadline();
    while (!status) {
        struct aether_completion message;
        aether_handle_t capability;
        status = wait_message(&stream->port, until, &message, &capability);
        if (status)
            break;
        drop(capability);
        struct ambus_control control;
        if (!ambus_decode(&message, &control) &&
            control.operation == AMBUS_REGISTER && !strcmp(route, control.name))
            return control.status;
    }
    return status;
}

int bus_stream_connect(struct bus_stream *stream, const char *name) {
    char route[AMBUS_NAME_SIZE];
    int status = route_name(route, name);
    if (status)
        return status;
    status = device_port_open(&stream->port);
    if (status)
        return status;
    int64_t listener = ambus_resolve(aether_entry_bootstrap()->endpoint, route,
                                     DEVICE_TIMEOUT_NS);
    if (listener < 0)
        return (int)listener;
    status = introduce((aether_handle_t)listener, stream->port.channel);
    drop((aether_handle_t)listener);
    struct aether_completion reply;
    aether_handle_t remote = 0;
    if (!status)
        status = wait_message(&stream->port, deadline(), &reply, &remote);
    if (!status)
        status = adopt(stream, &reply, remote);
    if (status)
        drop(remote);
    return status ? status : send_process(stream);
}

int bus_stream_accept(struct bus_stream *listener, struct bus_stream *stream) {
    struct aether_completion message;
    aether_handle_t remote;
    int status = aether_queue_receive(
        listener->port.queue, listener->port.mapping, &message, &remote);
    if (status)
        return status;
    status = adopt(stream, &message, remote);
    if (status) {
        drop(remote);
        return status;
    }
    status = device_port_open(&stream->port);
    if (!status)
        status = introduce(stream->remote, stream->port.channel);
    return status ? status : send_process(stream);
}

int bus_stream_pair(struct bus_stream *first, struct bus_stream *second) {
    struct aether_program_info self;
    int status = aether_program_info(AETHER_CURRENT_THREAD, &self);
    if (!status)
        status = device_port_open(&first->port);
    if (!status)
        status = device_port_open(&second->port);
    if (status)
        return status;
    int64_t remote =
        aether_duplicate_handle(second->port.channel, 0, AETHER_RIGHT_WRITE);
    if (remote < 0)
        return (int)remote;
    first->remote = (aether_handle_t)remote;
    remote =
        aether_duplicate_handle(first->port.channel, 0, AETHER_RIGHT_WRITE);
    if (remote < 0)
        return (int)remote;
    second->remote = (aether_handle_t)remote;
    first->program = second->program = self.identifier;
    first->identity = second->identity = self.identity;
    return AETHER_OK;
}

void bus_stream_close(struct bus_stream *stream) {
    if (stream->remote)
        (void)aether_channel_send(
            stream->remote, &(struct aether_message){.cookie = stream->sent});
    if (stream->port.channel)
        (void)aether_channel_close(stream->port.channel);
    device_port_close(&stream->port);
    drop(stream->remote);
    drop(stream->process);
    drop(stream->memory);
    *stream = (struct bus_stream){0};
}

bool bus_stream_closed(struct bus_stream *stream) {
    if (stream->eof || (stream->remote &&
                        aether_channel_status(stream->remote) == AETHER_CLOSED))
        return true;
    struct aether_program_info peer;
    return stream->process && !aether_program_info(stream->process, &peer) &&
           peer.state == AETHER_PROGRAM_DEAD;
}

static int prepare_read(struct bus_stream *stream) {
    struct aether_completion message;
    aether_handle_t cap = 0;
    int status;
    if (stream->await_process) {
        status = aether_queue_receive_ordered(
            stream->port.queue, stream->port.mapping, BUS_INTRODUCE_PROCESS,
            UINT64_MAX, &message, &cap);
        if (status == AETHER_BUSY && bus_stream_closed(stream)) {
            stream->eof = true;
            return AETHER_OK;
        }
        if (status)
            return status;
        struct aether_program_info peer;
        if (!cap || message.flags != AETHER_COMPLETION_THREAD ||
            message.cookie != BUS_INTRODUCE_PROCESS ||
            message.sender_program != stream->program ||
            message.control_length || aether_program_info(cap, &peer) ||
            peer.identifier != stream->program) {
            drop(cap);
            return AETHER_INVALID;
        }
        stream->process = cap;
        stream->await_process = false;
    }
    status = aether_queue_receive_ordered(
        stream->port.queue, stream->port.mapping, stream->received,
        AETHER_PACKET_SERIAL_MASK, &message, &cap);
    if (status == AETHER_BUSY && bus_stream_closed(stream)) {
        stream->eof = true;
        return AETHER_OK;
    }
    if (status)
        return status;
    if (message.sender_program != stream->program || message.offset ||
        message.cookie != stream->received || message.length > SIZE_MAX ||
        (cap ? message.flags != AETHER_COMPLETION_MEMORY || !message.length ||
                   message.control_length
             : message.flags || message.length)) {
        drop(cap);
        return AETHER_INVALID;
    }
    stream->received = (stream->received + 1) & AETHER_PACKET_SERIAL_MASK;
    stream->memory = cap;
    stream->offset = 0;
    stream->length = cap ? (size_t)message.length : message.control_length;
    stream->eof = !stream->length;
    if (!cap && stream->length)
        memcpy(stream->bytes, message.control, stream->length);
    return AETHER_OK;
}

bool bus_stream_readable(struct bus_stream *stream) {
    if (stream->offset != stream->length || stream->eof || stream->read_error)
        return true;
    if (!stream->remote)
        return aether_queue_pending(stream->port.mapping);
    int status = prepare_read(stream);
    if (status == AETHER_BUSY)
        return false;
    stream->read_error = status;
    return true;
}

int64_t bus_stream_read(struct bus_stream *stream, void *data, size_t bytes) {
    if (!bytes)
        return 0;
    if (!bus_stream_readable(stream))
        return AETHER_BUSY;
    if (stream->read_error)
        return stream->read_error;
    size_t available = stream->length - stream->offset;
    if (bytes > available)
        bytes = available;
    if (!bytes)
        return 0;
    if (stream->memory) {
        int status =
            aether_memory_read(stream->memory, stream->offset, data, bytes);
        if (status)
            return status;
    } else {
        memcpy(data, stream->bytes + stream->offset, bytes);
    }
    stream->offset += bytes;
    if (stream->offset == stream->length) {
        drop(stream->memory);
        stream->memory = 0;
    }
    return (int64_t)bytes;
}

int64_t bus_stream_write(struct bus_stream *stream, const void *first,
                         size_t first_size, const void *second,
                         size_t second_size) {
    if (!stream->remote || stream->eof)
        return AETHER_CLOSED;
    if (first_size > INT64_MAX || second_size > INT64_MAX - first_size ||
        second_size > SIZE_MAX - first_size)
        return AETHER_LIMIT;
    size_t total = first_size + second_size;
    if (!total)
        return 0;
    struct aether_message message = {.cookie = stream->sent};
    int status = AETHER_OK;
    if (total <= sizeof(message.control)) {
        message.control_length = (uint32_t)total;
        if (first_size)
            memcpy(message.control, first, first_size);
        if (second_size)
            memcpy(message.control + first_size, second, second_size);
    } else {
        int64_t handle =
            aether_memory_create(total, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (handle < 0)
            return handle;
        message.capability = (aether_handle_t)handle;
        message.length = total;
        message.rights = AETHER_RIGHT_READ;
        if (first_size)
            status =
                aether_memory_write(message.capability, 0, first, first_size);
        if (!status && second_size)
            status = aether_memory_write(message.capability, first_size, second,
                                         second_size);
        if (!status)
            status = aether_memory_seal(message.capability);
    }
    if (!status)
        status = aether_channel_send(stream->remote, &message);
    drop(message.capability);
    stream->retry_at =
        status == AETHER_BUSY
            ? (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000)
            : 0;
    if (status)
        return status;
    stream->sent = (stream->sent + 1) & AETHER_PACKET_SERIAL_MASK;
    return (int64_t)total;
}
