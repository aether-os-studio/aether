#include "net.h"
#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define DATA_COOKIE UINT64_MAX

static int receive(struct native_net *net, uint64_t cookie,
                   struct aether_net_control *out, uint64_t deadline) {
    for (;;) {
        struct aether_completion completion;
        aether_handle_t cap = 0;
        int rc = aether_queue_receive(net->reply.queue, net->reply.mapping,
                                      &completion, &cap);
        if (rc == AETHER_BUSY && cookie) {
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                return AETHER_TIMED_OUT;
            rc = aether_queue_wait(net->reply.queue, net->reply.mapping,
                                   deadline);
            if (!rc || rc == AETHER_INTERRUPTED)
                continue;
        }
        if (rc)
            return rc;
        struct aether_net_control control = {0};
        if (completion.control_length == sizeof(control))
            memcpy(&control, completion.control, sizeof(control));
        if (control.version == AETHER_NET_VERSION &&
            completion.sender_program &&
            (!net->owner || completion.sender_program == net->owner)) {
            if (cookie && completion.cookie == cookie &&
                control.operation == out->operation && control.status <= 0) {
                if (control.operation == AETHER_NET_HELLO && !control.status &&
                    cap && completion.flags == AETHER_COMPLETION_CHANNEL) {
                    net->channel = cap;
                    net->owner = completion.sender_program;
                    cap = 0;
                }
                if (!cap) {
                    *out = control;
                    return AETHER_OK;
                }
            } else if (completion.cookie == DATA_COOKIE && !cap) {
                net->complete(&control);
            } else if (!completion.cookie &&
                       control.operation == AETHER_NET_EVENT &&
                       control.socket && !cap) {
                net->event(&control);
            }
        }
        if (cap)
            (void)aether_destroy_handle(cap);
        if (!cookie)
            return AETHER_OK;
    }
}

int native_net_submit(struct native_net *net,
                      struct aether_net_control *control) {
    struct aether_message message = {.cookie = DATA_COOKIE,
                                     .control_length = sizeof(*control)};
    control->version = AETHER_NET_VERSION;
    memcpy(message.control, control, sizeof(*control));
    return aether_channel_send(net->channel, &message);
}

static int call(struct native_net *net, aether_handle_t endpoint,
                struct aether_net_control *control,
                struct aether_message *msg) {
    if (net->failure)
        return net->failure;
    msg->cookie = ++net->cookie;
    msg->control_length = sizeof(*control);
    control->version = AETHER_NET_VERSION;
    memcpy(msg->control, control, sizeof(*control));
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    int rc = aether_channel_call(endpoint, msg, net->reply.queue,
                                 net->reply.mapping, deadline);
    if (!rc || rc == AETHER_INTERRUPTED)
        rc = receive(net, msg->cookie, control, deadline);
    if (rc)
        net->failure = rc;
    return rc ? rc : control->status;
}

int native_net_call(struct native_net *net, struct aether_net_control *control,
                    aether_handle_t memory, uint64_t offset, size_t length) {
    struct aether_message msg = {
        .memory = memory, .offset = offset, .length = length};
    if (memory) {
        unsigned operation = control->operation;
        bool output = operation == AETHER_NET_RECEIVE ||
                      operation == AETHER_NET_INTERFACES ||
                      operation == AETHER_NET_TCP_INFO ||
                      operation == AETHER_NET_RESOLVE ||
                      operation == AETHER_NET_DNS_QUERY;
        msg.rights =
            AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
            ((output || operation == AETHER_NET_ATTACH) ? AETHER_RIGHT_WRITE
                                                        : 0);
    }
    return call(net, net->channel, control, &msg);
}

int native_net_open(struct native_net *net, aether_handle_t bus,
                    size_t window_size) {
    int64_t endpoint = ambus_resolve(bus, "net/0", DEVICE_TIMEOUT_NS);
    if (endpoint < 0)
        return (int)endpoint;
    int rc = device_port_open(&net->reply);
    if (!rc) {
        struct aether_net_control request = {.operation = AETHER_NET_HELLO};
        struct aether_message msg = {.capability = net->reply.channel,
                                     .rights = AETHER_RIGHT_WRITE |
                                               AETHER_RIGHT_INSPECT};
        rc = call(net, (aether_handle_t)endpoint, &request, &msg);
    }
    (void)aether_destroy_handle((aether_handle_t)endpoint);
    if (rc || !net->channel)
        return rc ? rc : AETHER_FAULT;
    uint32_t perms = AETHER_PROT_READ | AETHER_PROT_WRITE;
    int64_t resource = aether_memory_create_shared(window_size, perms);
    if (resource < 0)
        return (int)resource;
    net->memory = (aether_handle_t)resource;
    int64_t address = aether_map_any(0, net->memory, 0, window_size, perms);
    if (address < 0)
        return (int)address;
    net->bytes = (void *)(uintptr_t)address;
    net->size = window_size;
    struct aether_net_control request = {.operation = AETHER_NET_ATTACH};
    return native_net_call(net, &request, net->memory, 0, window_size);
}

void native_net_close(struct native_net *net) {
    if (net->channel) {
        (void)aether_channel_close(net->reply.channel);
        (void)aether_destroy_handle(net->channel);
    }
    device_port_close(&net->reply);
    if (net->bytes)
        (void)aether_unmap(0, (uintptr_t)net->bytes, net->size);
    if (net->memory)
        (void)aether_destroy_handle(net->memory);
}

int native_net_events(struct native_net *net, uint64_t deadline) {
    if (deadline && !aether_queue_pending(net->reply.mapping)) {
        int rc =
            aether_queue_wait(net->reply.queue, net->reply.mapping, deadline);
        if (rc == AETHER_TIMED_OUT || rc == AETHER_INTERRUPTED ||
            rc == AETHER_BUSY)
            return AETHER_OK;
        if (rc)
            return rc;
    }
    for (unsigned i = 0; i < 64; ++i) {
        int rc = receive(net, 0, NULL, 0);
        if (rc == AETHER_BUSY)
            return AETHER_OK;
        if (rc)
            return rc;
    }
    return AETHER_OK;
}
