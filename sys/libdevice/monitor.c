#include "internal.h"
#include <aether/monitor.h>
#include <aether/string.h>
#include <aether/umalloc.h>

int ambus_register_driver(aether_handle_t bus, aether_handle_t endpoint,
                          uint64_t cookie) {
    struct aether_program_info info;
    int status = aether_program_info(AETHER_CURRENT_THREAD, &info);
    if (status)
        return status;
    char name[AMBUS_NAME_SIZE];
    ambus_driver_name(name, info.identifier);
    return ambus_register(bus, endpoint, name, cookie);
}

struct ambus_member {
    struct ambus_member *next;
    char name[AMBUS_NAME_SIZE];
    aether_handle_t endpoint;
    uint64_t owner;
    void *object;
};

static void remove_member(struct ambus_monitor *m, struct ambus_member **link) {
    struct ambus_member *member = *link;
    *link = member->next;
    if (member->object)
        m->detach(member->object);
    device_drop(member->endpoint);
    ufree(member);
}

void ambus_monitor_close(struct ambus_monitor *m) {
    while (m->members)
        remove_member(m, &m->members);
    device_port_close(&m->notices);
    *m = (struct ambus_monitor){0};
}

static int reply(struct device_port *port, uint32_t operation,
                 struct ambus_control *response, aether_handle_t *out) {
    uint64_t end =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    for (;;) {
        struct aether_completion msg;
        aether_handle_t handle;
        int status =
            aether_queue_receive(port->queue, port->mapping, &msg, &handle);
        if (status == AETHER_BUSY) {
            status = aether_queue_wait(port->queue, port->mapping, end);
            if (status && status != AETHER_BUSY)
                return status;
            continue;
        }
        if (status)
            return status;
        if (ambus_decode(&msg, response) || response->operation != operation ||
            (out && !response->status &&
             msg.flags != AETHER_COMPLETION_CHANNEL)) {
            device_drop(handle);
            return AETHER_INVALID;
        }
        if (out && !response->status)
            *out = handle;
        else
            device_drop(handle);
        return response->status;
    }
}

static int next(aether_handle_t bus, struct device_port *port,
                const char *prefix, char *after, aether_handle_t *endpoint) {
    struct ambus_control control;
    int status = ambus_enumerate(bus, port->channel, prefix, after, 0);
    if (!status)
        status = reply(port, AMBUS_ENUMERATE, &control, endpoint);
    if (!status)
        memcpy(after, control.name, AMBUS_NAME_SIZE);
    return status;
}

int ambus_visit(aether_handle_t bus, const char *prefix, ambus_visit_fn visit,
                void *context) {
    if (!visit || !prefix ||
        strnlen(prefix, AMBUS_NAME_SIZE) == AMBUS_NAME_SIZE)
        return AETHER_INVALID;
    struct device_port port;
    int status = device_port_open(&port);
    if (status)
        return status;
    char name[AMBUS_NAME_SIZE] = {0};
    do {
        aether_handle_t endpoint;
        status = next(bus, &port, prefix, name, &endpoint);
        if (status) {
            if (status == AETHER_NOT_FOUND)
                status = AETHER_OK;
            break;
        }
        status = visit(context, name, endpoint);
        device_drop(endpoint);
    } while (!status);
    device_port_close(&port);
    return status;
}

int ambus_monitor_open(struct ambus_monitor *m, aether_handle_t bus,
                       const char *prefix, ambus_attach_fn attach,
                       ambus_detach_fn detach, void *context) {
    size_t length = strnlen(prefix, sizeof(m->prefix));
    if (!length || length == sizeof(m->prefix) || !attach || !detach)
        return AETHER_INVALID;
    *m = (struct ambus_monitor){
        .bus = bus, .attach = attach, .detach = detach, .context = context};
    memcpy(m->prefix, prefix, length + 1);
    int status = device_port_open(&m->notices);
    if (!status)
        status = ambus_watch(bus, m->notices.channel, prefix, 0);
    if (!status) {
        struct ambus_control response;
        status = reply(&m->notices, AMBUS_WATCH, &response, NULL);
    }
    if (status)
        ambus_monitor_close(m);
    return status;
}

/* Merge two byte-ordered walks. Do not tear down unaffected sessions on a
 * notice and do not reuse a name whose publisher has changed. The separate
 * replies queue leaves notices during enumeration pending for the next pass. */
static int reconcile(struct ambus_monitor *m, struct device_port *port) {
    char after[AMBUS_NAME_SIZE] = {0};
    struct ambus_member **link = &m->members;
    for (;;) {
        struct ambus_control control;
        aether_handle_t endpoint;
        int status = next(m->bus, port, m->prefix, after, &endpoint);
        if (status == AETHER_NOT_FOUND) {
            while (*link)
                remove_member(m, link);
            return AETHER_OK;
        }
        if (status)
            return status;
        device_drop(endpoint);
        status = ambus_lookup_owner(m->bus, port->channel, after, 0);
        if (!status)
            status = reply(port, AMBUS_LOOKUP_OWNER, &control, &endpoint);
        if (status == AETHER_NOT_FOUND)
            continue;
        if (status)
            return status;
        uint64_t owner;
        memcpy(&owner, control.name, sizeof(owner));
        while (*link && memcmp((*link)->name, after, sizeof(after)) < 0)
            remove_member(m, link);
        if (*link && !memcmp((*link)->name, after, sizeof(after))) {
            if (owner == (*link)->owner &&
                aether_channel_status((*link)->endpoint) == AETHER_OK) {
                device_drop(endpoint);
                link = &(*link)->next;
                continue;
            }
            remove_member(m, link);
        }
        struct ambus_member *member = ucalloc(1, sizeof(*member));
        if (!member) {
            device_drop(endpoint);
            return AETHER_NO_MEMORY;
        }
        memcpy(member->name, after, sizeof(after));
        member->owner = owner;
        member->endpoint = endpoint;
        member->object = m->attach(m->context, member->name, endpoint);
        if (!member->object) {
            device_drop(endpoint);
            ufree(member);
            continue;
        }
        member->next = *link;
        *link = member;
        link = &member->next;
    }
}

int ambus_monitor_refresh(struct ambus_monitor *m) {
    while (aether_queue_pending(m->notices.mapping)) {
        struct aether_completion msg;
        aether_handle_t handle;
        int status = aether_queue_receive(m->notices.queue, m->notices.mapping,
                                          &msg, &handle);
        if (status == AETHER_BUSY)
            break;
        if (status)
            return status;
        device_drop(handle);
    }
    struct device_port port;
    int status = device_port_open(&port);
    if (!status) {
        status = reconcile(m, &port);
        device_port_close(&port);
    }
    return status;
}
