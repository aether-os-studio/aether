#include "internal.h"
#include <aether/ambus.h>
#include <aether/string.h>

void device_port_close(struct device_port *port) {
    if (port->mapping)
        (void)aether_unmap(0, (uintptr_t)port->mapping,
                           port->mapping->mapping_size);
    device_drop(port->channel);
    device_drop(port->queue);
    *port = (struct device_port){0};
}

int device_port_open(struct device_port *port) {
    *port = (struct device_port){0};
    int64_t value = aether_queue_create(AETHER_QUEUE_FAST_CAPACITY);
    if (value < 0)
        return (int)value;
    port->queue = (aether_handle_t)value;
    value = aether_queue_map(port->queue, 0, 0);
    if (value < 0)
        goto fail;
    port->mapping = (const void *)(uintptr_t)value;
    value = aether_channel_create(port->queue);
    if (value < 0)
        goto fail;
    port->channel = (aether_handle_t)value;
    return AETHER_OK;
fail:
    device_port_close(port);
    return (int)value;
}

static int exchange(struct device_session *s, aether_handle_t endpoint,
                    struct device_rpc *rpc, const struct device_cap *offer,
                    struct device_cap *out) {
    if (!endpoint)
        return AETHER_BAD_HANDLE;
    if (out)
        *out = (struct device_cap){0};
    uint32_t method = rpc->method;
    rpc->version = DEVICE_VERSION;
    rpc->reserved = 0;
    rpc->status = 0;
    struct aether_message request = {.control_length = sizeof(*rpc),
                                     .cookie = ++s->cookie};
    memcpy(request.control, rpc, sizeof(*rpc));
    if (offer) {
        request.capability = offer->handle;
        request.rights = offer->rights;
        request.length = offer->length;
    }
    uint64_t until =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    int status = aether_channel_call(endpoint, &request, s->reply.queue,
                                     s->reply.mapping, until);
    while (status == AETHER_OK || status == AETHER_INTERRUPTED) {
        struct aether_completion c;
        aether_handle_t received;
        status = aether_queue_receive(s->reply.queue, s->reply.mapping, &c,
                                      &received);
        if (status == AETHER_BUSY) {
            /* A queue wait is a readiness hint. It can return OK on expiry
             * or after the server exits without replying. */
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= until)
                return aether_channel_status(endpoint) == AETHER_CLOSED
                           ? AETHER_CLOSED
                           : AETHER_TIMED_OUT;
            status = aether_queue_wait(s->reply.queue, s->reply.mapping, until);
            continue;
        }
        if (status != AETHER_OK)
            break;
        if (c.cookie != request.cookie) {
            device_drop(received);
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= until)
                return AETHER_TIMED_OUT;
            continue;
        }
        if (c.control_length == sizeof(*rpc))
            memcpy(rpc, c.control, sizeof(*rpc));
        if (c.control_length != sizeof(*rpc) ||
            rpc->version != DEVICE_VERSION || rpc->method != method ||
            rpc->status > 0 || rpc->reserved || !c.sender_program ||
            (s->owner && s->owner != c.sender_program) || c.offset ||
            (received && (!out || rpc->status ||
                          c.flags != (method == DEVICE_CONNECT
                                          ? AETHER_COMPLETION_CHANNEL
                                          : AETHER_COMPLETION_MEMORY)))) {
            device_drop(received);
            return AETHER_INVALID;
        }
        s->owner = c.sender_program;
        if (out)
            *out = (struct device_cap){.handle = received, .length = c.length};
        return rpc->status;
    }
    return status;
}

int device_connect_at(struct device_session *s, aether_handle_t endpoint,
                      uint32_t protocol, uint64_t required, uint64_t optional) {
    *s = (struct device_session){0};
    int status = device_port_open(&s->reply);
    if (status)
        return status;
    struct device_rpc rpc = {.method = DEVICE_CONNECT,
                             .arg = {protocol, required, optional}};
    struct device_cap result = {0};
    const struct device_cap offer = {.handle = s->reply.channel,
                                     .rights = AETHER_RIGHT_WRITE};
    /* A legacy connect carrying a capability can overtake the inline
     * registration acknowledgement on the driver's fast ring. */
    uint64_t until =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    do {
        status = exchange(s, endpoint, &rpc, &offer, &result);
        if (status == AETHER_BUSY)
            (void)aether_yield();
    } while (status == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < until);
    if (!status && (!result.handle || rpc.arg[0] != protocol ||
                    (rpc.arg[1] & required) != required ||
                    (rpc.arg[1] & ~(required | optional))))
        status = AETHER_NOT_SUPPORTED;
    if (status) {
        device_drop(result.handle);
        device_port_close(&s->reply);
        return status;
    }
    s->channel = result.handle;
    s->features = rpc.arg[1];
    return AETHER_OK;
}

int device_connect(struct device_session *s, aether_handle_t bus,
                   const char *name, uint32_t protocol, uint64_t required,
                   uint64_t optional) {
    int64_t endpoint = ambus_resolve(bus, name, DEVICE_TIMEOUT_NS);
    if (endpoint < 0)
        return (int)endpoint;
    int status = device_connect_at(s, (aether_handle_t)endpoint, protocol,
                                   required, optional);
    device_drop((aether_handle_t)endpoint);
    return status;
}

void device_disconnect(struct device_session *s) {
    if (s->channel) {
        struct device_rpc rpc = {.version = DEVICE_VERSION,
                                 .method = DEVICE_DISCONNECT};
        struct aether_message message = {.control_length = sizeof(rpc)};
        memcpy(message.control, &rpc, sizeof(rpc));
        (void)aether_channel_send(s->channel, &message);
    }
    device_abandon(s);
}

void device_abandon(struct device_session *s) {
    device_drop(s->channel);
    device_lanes_close(&s->lanes);
    device_port_close(&s->reply);
    *s = (struct device_session){0};
}

int device_invoke(struct device_session *s, struct device_rpc *rpc,
                  const struct device_cap *offer, struct device_cap *out) {
    if (rpc->method < DEVICE_FIRST_METHOD)
        return AETHER_INVALID;
    return exchange(s, s->channel, rpc, offer, out);
}

int device_control(struct device_session *s, struct device_rpc *rpc) {
    return device_invoke(s, rpc, NULL, NULL);
}

int device_detach(struct device_session *s, uint32_t key) {
    struct device_rpc rpc = {.method = DEVICE_DETACH, .arg = {key}};
    int status = exchange(s, s->channel, &rpc, NULL, NULL);
    if (!status)
        device_lane_remove(&s->lanes, key);
    return status;
}

int device_attach(struct device_session *s, uint32_t key,
                  enum device_direction direction, size_t minimum,
                  struct device_lane **out) {
    if (!out)
        return AETHER_INVALID;
    if (device_lane_find(s->lanes, key))
        return AETHER_EXISTS;
    size_t capacity, mapped;
    int status = device_lane_size(direction, minimum, &capacity, &mapped);
    if (status)
        return status;
    struct device_rpc rpc = {.method = DEVICE_ATTACH,
                             .arg = {key, direction, capacity}};
    struct device_cap result;
    status = exchange(s, s->channel, &rpc, NULL, &result);
    if (status)
        return status;
    status = !result.handle || result.length != mapped
                 ? AETHER_INVALID
                 : device_lane_map(&s->lanes, key, direction, true, capacity,
                                   result.handle);
    device_drop(result.handle);
    if (status)
        (void)device_detach(s, key);
    else
        *out = s->lanes;
    return status;
}
