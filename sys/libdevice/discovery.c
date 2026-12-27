#include <aether/boot.h>
#include <aether/ddi.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct ddi_candidate {
    struct ddi_parent_info parent;
    bool probed;
};

void ddi_unsubscribe(struct ddi_discovery *d) {
    device_disconnect(&d->session);
    device_port_close(&d->notices);
    ufree(d->pending);
    *d = (struct ddi_discovery){0};
}

int ddi_subscribe(struct ddi_discovery *d) {
    *d = (struct ddi_discovery){.dirty = true};
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !boot->ddi)
        return AETHER_DENIED;
    int status = device_port_open(&d->notices);
    if (!status)
        status = device_connect_at(&d->session, boot->ddi, DDI_PROTOCOL, 0, 0);
    if (!status) {
        struct device_rpc rpc = {.method = DDI_SUBSCRIBE};
        const struct device_cap offer = {.handle = d->notices.channel,
                                         .rights = AETHER_RIGHT_WRITE |
                                                   AETHER_RIGHT_DUPLICATE};
        status = device_invoke(&d->session, &rpc, &offer, NULL);
    }
    if (status)
        ddi_unsubscribe(d);
    return status;
}

/* Refresh only on a change notification. A new owner of an old name must be
 * probed again. A snapshot replaces the entire set, reclaiming old entries. */
static int snapshot(struct ddi_discovery *d) {
    struct device_lane *lane = device_lane_find(d->session.lanes, DDI_METADATA);
    size_t count;
    for (;;) {
        struct device_rpc rpc = {.method = DDI_PARENTS};
        int status = device_control(&d->session, &rpc);
        if (status && status != AETHER_NO_SPACE)
            return status;
        if (rpc.arg[0] > SIZE_MAX / sizeof(struct ddi_candidate))
            return AETHER_LIMIT;
        count = (size_t)rpc.arg[0];
        if (!status)
            break;
        size_t bytes = count * sizeof(struct ddi_parent_info);
        if (!bytes || (lane && bytes <= lane->capacity))
            return AETHER_INVALID;
        if (lane && (status = device_detach(&d->session, DDI_METADATA)))
            return status;
        status = device_attach(&d->session, DDI_METADATA, DEVICE_WINDOW, bytes,
                               &lane);
        if (status)
            return status;
    }
    struct ddi_parent_info *parents =
        device_window(lane, 0, count * sizeof(*parents));
    if (count && !parents)
        return AETHER_INVALID;
    struct ddi_candidate *current =
        count ? ucalloc(count, sizeof(*current)) : NULL;
    if (count && !current)
        return AETHER_NO_MEMORY;
    for (size_t i = 0; i < count; ++i) {
        struct ddi_parent_info *p = &current[i].parent;
        *p = parents[i];
        if (!p->program || !*p->name || p->name[AMBUS_NAME_SIZE - 1]) {
            ufree(current);
            return AETHER_INVALID;
        }
        for (size_t j = 0; j < d->count; ++j) {
            const struct ddi_candidate *old = &d->pending[j];
            if (p->program == old->parent.program &&
                !memcmp(p->name, old->parent.name, sizeof(p->name))) {
                current[i].probed = old->probed;
                break;
            }
        }
    }
    ufree(d->pending);
    d->pending = current;
    d->count = count;
    d->dirty = false;
    d->retry_at = 0;
    return AETHER_OK;
}

int ddi_discover(struct ddi_discovery *d, ddi_probe_fn probe, void *context) {
    struct device_port *port = &d->notices;
    while (aether_queue_pending(port->mapping)) {
        struct aether_completion c;
        aether_handle_t handle;
        int status =
            aether_queue_receive(port->queue, port->mapping, &c, &handle);
        if (status == AETHER_BUSY)
            break;
        if (status)
            return status;
        if (handle)
            (void)aether_destroy_handle(handle);
        if (c.sender_program == d->session.owner)
            d->dirty = true;
    }
    if (d->dirty) {
        int status = snapshot(d);
        if (status)
            return status;
    } else if (!d->retry_at ||
               (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < d->retry_at)
        return AETHER_OK;
    d->retry_at = 0;
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    for (size_t i = 0; i < d->count; ++i) {
        struct ddi_candidate *item = &d->pending[i];
        if (item->probed)
            continue;
        int64_t endpoint =
            ambus_resolve_owned(boot->endpoint, item->parent.name,
                                item->parent.program, DEVICE_TIMEOUT_NS);
        int status;
        if (endpoint < 0)
            status = (int)endpoint;
        else {
            status =
                probe(context, item->parent.name, (aether_handle_t)endpoint);
            (void)aether_destroy_handle((aether_handle_t)endpoint);
        }
        if (status == AETHER_BUSY || status == AETHER_NO_MEMORY ||
            status == AETHER_TIMED_OUT || status == AETHER_INTERRUPTED)
            d->retry_at = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                          UINT64_C(100000000);
        else
            item->probed = true;
    }
    return AETHER_OK;
}
