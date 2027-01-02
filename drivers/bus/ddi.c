#include "bus.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct route {
    struct route *next;
    uint32_t index, line;
    struct device_peer *owner;
};
static struct route *routes;

struct subscription {
    uint64_t revision;
    aether_handle_t channel;
};

/* Collapse bursts into one hint. A full notification queue is retried by
 * the bus loop. The snapshot itself is always taken under the bus loop. */
void ddi_notify(void) {
    for (struct device_peer *peer = platform.ddi.peers; peer;
         peer = peer->next) {
        struct subscription *sub = peer->context;
        if (!sub)
            continue;
        struct instance *instance = bus_owner(peer->program);
        if (!instance || sub->revision == instance->binding->revision)
            continue;
        struct aether_message changed = {.cookie = instance->binding->revision};
        int status = aether_channel_send(sub->channel, &changed);
        if (status != AETHER_BUSY)
            sub->revision = changed.cookie;
    }
}

static int subscribe(struct device_peer *peer, struct binding *binding,
                     aether_handle_t channel) {
    if (peer->context || !channel || aether_channel_status(channel))
        return AETHER_INVALID;
    int64_t copy = aether_duplicate_handle(channel, 0, AETHER_RIGHT_WRITE);
    if (copy < 0)
        return (int)copy;
    struct subscription *sub = umalloc(sizeof(*sub));
    if (!sub) {
        (void)aether_destroy_handle((aether_handle_t)copy);
        return AETHER_NO_MEMORY;
    }
    *sub = (struct subscription){.channel = (aether_handle_t)copy,
                                 .revision = binding->revision};
    peer->context = sub;
    return AETHER_OK;
}

static int snapshot(struct device_peer *peer, struct instance *instance,
                    struct device_rpc *rpc) {
    struct device_lane *lane = device_lane_find(peer->lanes, DDI_METADATA);
    size_t capacity =
        lane ? lane->capacity / sizeof(struct ddi_parent_info) : 0;
    struct ddi_parent_info *out =
        device_window(lane, 0, capacity * sizeof(*out));
    size_t count = 0;
    struct binding *b = instance->binding;
    for (struct instance *p = b->parents; p; p = p->next) {
        if (!p->parent || !p->eligible || (b->per_parent && instance != p))
            continue;
        if (count < capacity) {
            out[count].program = p->parent;
            memcpy(out[count].name, p->name, sizeof(p->name));
        }
        ++count;
    }
    rpc->arg[0] = count;
    return count <= capacity ? AETHER_OK : AETHER_NO_SPACE;
}

static int admit(struct device_peer *peer) {
    return bus_owner(peer->program) ? AETHER_OK : AETHER_DENIED;
}

static void revoke(struct device_peer *peer) {
    struct subscription *sub = peer->context;
    if (sub) {
        (void)aether_destroy_handle(sub->channel);
        ufree(sub);
    }
    struct route **at = &routes;
    while (*at) {
        struct route *route = *at;
        if (route->owner != peer) {
            at = &route->next;
            continue;
        }
        (void)aether_device_irq(platform.boot->devices, route->index,
                                route->line, 0, 0);
        *at = route->next;
        ufree(route);
    }
}

void forget_driver(uint64_t program) {
    for (struct device_peer *peer = platform.ddi.peers; peer; peer = peer->next)
        if (peer->program == program)
            peer->closing = true;
}

static int route_irq(struct device_peer *peer, uint32_t index, uint32_t line,
                     aether_handle_t channel, uint64_t cookie) {
    struct route **at = &routes;
    while (*at && ((*at)->index != index || (*at)->line != line))
        at = &(*at)->next;
    if (*at && (*at)->owner != peer)
        return AETHER_BUSY;
    struct route *route = *at;
    if (!route && channel) {
        route = umalloc(sizeof(*route));
        if (!route)
            return AETHER_NO_MEMORY;
        *route = (struct route){.owner = peer, .index = index, .line = line};
    }
    int status =
        aether_device_irq(platform.boot->devices, index, line, channel, cookie);
    if (status) {
        if (!*at)
            ufree(route);
    } else if (channel) {
        *at = route;
    } else if (route) {
        *at = route->next;
        ufree(route);
    }
    return status;
}

static int grant_memory(int64_t handle, uint64_t length,
                        struct device_cap *out) {
    if (handle < 0)
        return (int)handle;
    *out = (struct device_cap){
        .handle = (aether_handle_t)handle,
        .length = length,
        .rights = AETHER_RIGHT_MANAGE | AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
                  AETHER_RIGHT_WRITE | AETHER_RIGHT_INSPECT |
                  AETHER_RIGHT_TRANSFER | AETHER_RIGHT_DUPLICATE};
    return AETHER_OK;
}

static int describe(struct grant *resources, struct device_rpc *rpc,
                    struct device_cap *out) {
    size_t count = 0;
    for (struct grant *g = resources; g; g = g->next)
        ++count;
    if (!count)
        return AETHER_NOT_FOUND;
    if (count >
        (SIZE_MAX - AETHER_PAGE_SIZE) / sizeof(struct aether_device_info))
        return AETHER_LIMIT;
    size_t bytes = count * sizeof(struct aether_device_info);
    size_t mapped =
        (bytes + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t memory =
        aether_memory_create(mapped, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    *out = (struct device_cap){.handle = (aether_handle_t)memory,
                               .length = bytes,
                               .rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP};
    int64_t address = aether_map_any(0, out->handle, 0, mapped,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return (int)address;
    struct aether_device_info *info = (void *)(uintptr_t)address;
    for (struct grant *g = resources; g; g = g->next)
        *info++ = g->node->info;
    rpc->arg[0] = count;
    return aether_unmap(0, (uintptr_t)address, mapped);
}

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)peer;
    (void)capacity;
    return key == DDI_METADATA && direction == DEVICE_WINDOW ? AETHER_OK
                                                             : AETHER_INVALID;
}

static int report(struct device_peer *peer, uint64_t name, uint64_t alias) {
    if (!name || name >= AMBUS_NAME_SIZE || !alias ||
        alias > SIZE_MAX - (size_t)name - 2)
        return AETHER_INVALID;
    size_t bytes = (size_t)(name + alias);
    const char *data =
        device_window(device_lane_find(peer->lanes, DDI_METADATA), 0, bytes);
    if (!data)
        return AETHER_INVALID;
    /* Match a private snapshot. The shared window remains writable by
     * the reporting driver throughout the call. */
    char *service = umalloc(bytes + 2);
    if (!service)
        return AETHER_NO_MEMORY;
    char *pattern = service + name + 1;
    memcpy(service, data, (size_t)name);
    service[name] = 0;
    memcpy(pattern, data + name, (size_t)alias);
    pattern[alias] = 0;
    int result = strlen(service) == name && strlen(pattern) == alias
                     ? report_alias(peer->program, service, pattern)
                     : AETHER_INVALID;
    ufree(service);
    return result;
}

static int dispatch(struct device_peer *peer, struct device_rpc *rpc,
                    const struct device_cap *offer, struct device_cap *out) {
    struct instance *instance = bus_owner(peer->program);
    if (!instance)
        return AETHER_DENIED;
    uint64_t *args = rpc->arg;
    if (rpc->method == DDI_CONSOLE_CLAIM) {
        if (instance->loaded)
            return AETHER_DENIED;
        if (!offer->handle || !offer->length)
            return AETHER_INVALID;
        int64_t since =
            aether_device_console_claim(platform.boot->devices, offer->handle);
        if (since < 0)
            return (int)since;
        args[0] = (uint64_t)since;
        return AETHER_OK;
    }
    if (rpc->method == DDI_DMA) {
        if (!offer->handle || !offer->length || !args[0] ||
            args[0] > SIZE_MAX || args[1] > AETHER_DMA_ANY_RUNS)
            return AETHER_INVALID;
        /* The caller lends its opened resource. The kernel validates the
         * DMA domain, and retains it for the lifetime of the allocation. */
        int64_t dma =
            args[1] == AETHER_DMA_ANY_RUNS
                ? aether_dma_create_runs(offer->handle, (size_t)args[0])
                : aether_dma_create(offer->handle, (size_t)args[0]);
        return grant_memory(dma, args[0], out);
    }
    if (rpc->method == DDI_SUBSCRIBE)
        return subscribe(peer, instance->binding, offer->handle);
    if (offer->handle && rpc->method != DDI_IRQ)
        return AETHER_INVALID;
    if (rpc->method == DDI_PARENTS)
        return snapshot(peer, instance, rpc);
    if (rpc->method == DDI_REPORT)
        return report(peer, args[0], args[1]);
    struct grant *g = instance->grants;
    if (rpc->method == DDI_RESOURCE)
        return describe(g, rpc, out);
    while (g && g->node->info.index != args[0])
        g = g->next;
    if (!g)
        return AETHER_DENIED;
    const struct aether_device_info *d = &g->node->info;
    aether_handle_t authority = platform.boot->devices;
    switch (rpc->method) {
    case DDI_PARENT:
        if (!g->node->parent)
            return AETHER_NOT_FOUND;
        args[0] = g->node->parent->info.index;
        return AETHER_OK;
    case DDI_OPEN:
        if (g->ancestor)
            return AETHER_DENIED;
        return grant_memory(aether_device_open(authority, d->index), d->size,
                            out);
    case DDI_CONFIG: {
        if (args[1] > UINT32_MAX || args[2] > UINT32_MAX)
            return AETHER_INVALID;
        int64_t value = aether_device_config(
            authority, d->index, (uint32_t)args[1], (uint32_t)args[2]);
        if (value < 0)
            return (int)value;
        args[0] = (uint64_t)value;
        return AETHER_OK;
    }
    case DDI_IRQ:
        if (g->ancestor || offer->length || args[1] >= d->interrupt_count)
            return AETHER_INVALID;
        return route_irq(peer, d->index, (uint32_t)args[1], offer->handle,
                         args[2]);
    default:
        return AETHER_NOT_SUPPORTED;
    }
}

const struct device_ops ddi_ops = {.protocol = DDI_PROTOCOL,
                                   .connect = admit,
                                   .disconnect = revoke,
                                   .attach = attach,
                                   .control = dispatch};
