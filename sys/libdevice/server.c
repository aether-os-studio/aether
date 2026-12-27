#include "internal.h"
#include <aether/ambus.h>
#include <aether/device-server.h>
#include <aether/string.h>
#include <aether/umalloc.h>

static void retire(struct device_server *server, struct device_peer **link) {
    struct device_peer *peer = *link;
    *link = peer->next;
    if (server->ops->disconnect)
        server->ops->disconnect(peer);
    device_lanes_close(&peer->lanes);
    device_drop(peer->reply);
    ufree(peer);
}

void device_server_close(struct device_server *server) {
    while (server->peers)
        retire(server, &server->peers);
    device_port_close(&server->port);
}

int device_server_open(struct device_server *server, aether_handle_t bus,
                       const char *name, const struct device_ops *ops) {
    *server = (struct device_server){.ops = ops};
    int status = device_port_open(&server->port);
    if (status)
        return status;
    if (!name) {
        server->registered = true;
        return AETHER_OK;
    }
    uint64_t until =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    do {
        status = ambus_register(bus, server->port.channel, name, 1);
        if (status == AETHER_BUSY)
            (void)aether_yield();
    } while (status == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < until);
    if (status)
        device_server_close(server);
    return status;
}

static int respond(aether_handle_t reply, uint64_t cookie,
                   const struct device_rpc *rpc, struct device_cap result) {
    struct aether_message msg = {.control_length = sizeof(*rpc),
                                 .cookie = cookie};
    memcpy(msg.control, rpc, sizeof(*rpc));
    if (!rpc->status) {
        msg.capability = result.handle;
        msg.rights = result.rights;
        msg.length = result.length;
    }
    int status = aether_channel_send(reply, &msg);
    device_drop(result.handle);
    return status;
}

static void connect_peer(struct device_server *server, struct device_rpc *rpc,
                         const struct aether_completion *c,
                         aether_handle_t reply) {
    const struct device_ops *ops = server->ops;
    struct device_peer *peer = NULL;
    struct device_cap result = {0};
    if (rpc->arg[0] != ops->protocol || (rpc->arg[1] & ~ops->features)) {
        rpc->status = AETHER_NOT_SUPPORTED;
    } else if (!server->registered) {
        rpc->status = AETHER_BUSY;
    } else if (!(peer = ucalloc(1, sizeof(*peer)))) {
        rpc->status = AETHER_NO_MEMORY;
    } else {
        peer->service = server->context;
        peer->program = c->sender_program;
        peer->features = (rpc->arg[1] | rpc->arg[2]) & ops->features;
        peer->tag = ++server->serial;
        peer->reply = reply;
        rpc->arg[1] = peer->features;
        int64_t channel =
            aether_channel_create_tagged(server->port.queue, peer->tag);
        if (channel < 0)
            rpc->status = (int32_t)channel;
        else {
            result.handle = (aether_handle_t)channel;
            result.rights = AETHER_RIGHT_WRITE;
            if (ops->connect)
                rpc->status = ops->connect(peer);
        }
    }
    int delivery = respond(reply, c->cookie, rpc, result);
    if (peer) {
        peer->next = server->peers;
        server->peers = peer;
        if (delivery || rpc->status)
            retire(server, &server->peers);
    } else {
        device_drop(reply);
    }
}

static int attach(struct device_server *server, struct device_peer *peer,
                  const struct device_rpc *rpc, struct device_cap *result) {
    if (!server->ops->attach)
        return AETHER_NOT_SUPPORTED;
    if (rpc->arg[0] > UINT32_MAX || rpc->arg[1] > UINT32_MAX ||
        rpc->arg[2] > SIZE_MAX)
        return AETHER_INVALID;
    uint32_t key = (uint32_t)rpc->arg[0];
    enum device_direction direction = (enum device_direction)rpc->arg[1];
    size_t capacity, mapped;
    if (device_lane_size(direction, (size_t)rpc->arg[2], &capacity, &mapped) ||
        capacity != rpc->arg[2])
        return AETHER_INVALID;
    if (device_lane_find(peer->lanes, key))
        return AETHER_EXISTS;
    int status = server->ops->attach(peer, key, direction, capacity);
    if (status)
        return status;
    int64_t memory = aether_memory_create_shared(mapped, AETHER_PROT_READ |
                                                             AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    *result = (struct device_cap){
        .handle = (aether_handle_t)memory,
        .length = mapped,
        .rights = AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP};
    return device_lane_map(&peer->lanes, key, direction, false, capacity,
                           result->handle);
}

int device_complete(struct device_peer *peer, int status,
                    struct device_rpc *rpc) {
    if (!peer->pending || !rpc || status > 0)
        return AETHER_INVALID;
    rpc->version = DEVICE_VERSION;
    rpc->method = peer->pending;
    rpc->reserved = 0;
    rpc->status = status;
    peer->pending = 0;
    if (peer->closing)
        return AETHER_CLOSED;
    int result =
        respond(peer->reply, peer->cookie, rpc, (struct device_cap){0});
    peer->closing = result != AETHER_OK;
    return result;
}

static int dispatch(struct device_server *server,
                    const struct aether_completion *c,
                    aether_handle_t received) {
    struct device_rpc rpc;
    if (c->control_length != sizeof(rpc) || !c->sender_program)
        goto drop;
    memcpy(&rpc, c->control, sizeof(rpc));
    if (rpc.version != DEVICE_VERSION) {
        struct ambus_control bus;
        if (!c->tag && !received && !server->registered && c->cookie == 1 &&
            ambus_decode(c, &bus) == AETHER_OK &&
            bus.operation == AMBUS_REGISTER) {
            server->registered = bus.status == AETHER_OK;
            return bus.status;
        }
        goto drop;
    }
    if (rpc.status || rpc.reserved || c->offset)
        goto drop;
    if (!c->tag) {
        if (rpc.method == DEVICE_CONNECT && received &&
            c->flags == AETHER_COMPLETION_CHANNEL) {
            connect_peer(server, &rpc, c, received);
            return AETHER_OK;
        }
        goto drop;
    }
    struct device_peer **link = &server->peers;
    while (*link && (*link)->tag != c->tag)
        link = &(*link)->next;
    struct device_peer *peer = *link;
    if (!peer || peer->program != c->sender_program)
        goto drop;
    if (peer->closing)
        goto drop;
    if (peer->pending) {
        if (rpc.method == DEVICE_DISCONNECT)
            peer->closing = true;
        else {
            rpc.status = AETHER_BUSY;
            (void)respond(peer->reply, c->cookie, &rpc, (struct device_cap){0});
        }
        goto drop;
    }
    struct device_cap result = {0};
    if (received && (rpc.method < DEVICE_FIRST_METHOD ||
                     (c->flags != AETHER_COMPLETION_MEMORY &&
                      c->flags != AETHER_COMPLETION_CHANNEL))) {
        rpc.status = AETHER_INVALID;
    } else if (rpc.method == DEVICE_DISCONNECT) {
        retire(server, link);
        goto drop;
    } else if (rpc.method == DEVICE_ATTACH) {
        rpc.status = attach(server, peer, &rpc, &result);
    } else if (rpc.method == DEVICE_DETACH) {
        uint32_t key = (uint32_t)rpc.arg[0];
        if (rpc.arg[0] > UINT32_MAX || !device_lane_find(peer->lanes, key))
            rpc.status = AETHER_NOT_FOUND;
        else
            device_lane_remove(&peer->lanes, key);
    } else if (rpc.method >= DEVICE_FIRST_METHOD && server->ops->control) {
        const struct device_cap offer = {.handle = received,
                                         .length = c->length};
        peer->cookie = c->cookie;
        peer->pending = rpc.method;
        rpc.status = server->ops->control(peer, &rpc, &offer, &result);
        if (rpc.status == DEVICE_DEFERRED) {
            device_drop(result.handle);
            goto drop;
        }
        peer->pending = 0;
    } else {
        rpc.status = AETHER_NOT_SUPPORTED;
    }
    if (respond(peer->reply, c->cookie, &rpc, result) != AETHER_OK)
        retire(server, link);
drop:
    device_drop(received);
    return AETHER_OK;
}

int device_server_poll(struct device_server *server) {
    struct device_port *port = &server->port;
    for (uint32_t i = 0; i < port->mapping->capacity; ++i) {
        struct aether_completion c;
        aether_handle_t received;
        int status =
            aether_queue_receive(port->queue, port->mapping, &c, &received);
        if (status == AETHER_BUSY)
            break;
        if (status)
            return status;
        status = dispatch(server, &c, received);
        if (status)
            return status;
    }
    for (struct device_peer **link = &server->peers; *link;) {
        struct device_peer *peer = *link;
        if (!peer->pending &&
            (peer->closing ||
             aether_channel_status(peer->reply) == AETHER_CLOSED))
            retire(server, link);
        else
            link = &(*link)->next;
    }
    return AETHER_OK;
}

int device_server_wait(struct device_server *server, uint64_t deadline) {
    int status =
        aether_queue_wait(server->port.queue, server->port.mapping, deadline);
    return status == AETHER_TIMED_OUT || status == AETHER_INTERRUPTED
               ? AETHER_OK
               : status;
}
