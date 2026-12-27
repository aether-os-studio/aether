#include "netserver.h"
#include <aether/format.h>
#include <aether/net-link-ring.h>
#include <aether/net-link.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* Each provider has a private return queue. The sender identity is checked
 * again on each frame even if the provider delegates a channel. */
struct tx {
    struct tx *next;
    uint64_t cookie;
    uint32_t length;
    net_device_complete complete;
    void *context;
};

struct external_link {
    struct net_service *service;
    struct net_interface *iface;
    aether_handle_t provider, queue, session;
    const struct aether_queue_header *mapping;
    uint64_t owner, cookie;
    struct net_device_info info;
    net_device_rx_callback received;
    void *context;
    struct tx *pending;
    struct tx *shared_tx;
    struct aether_link_ring ring;
    uint8_t *rx;
    size_t rx_capacity;
    uint8_t bytes[];
};

static int transmit(void *context, uint32_t length, net_device_fill fill,
                    void *source, void *target, net_device_complete complete) {
    struct external_link *link = context;
    if (!link->provider)
        return AETHER_BUSY;
    if (length < 14 || length > link->info.max_frame)
        return AETHER_INVALID;
    if (link->ring.local) {
        if (!link->ring.peer)
            return AETHER_BUSY;
        uint8_t *bytes = aether_link_ring_reserve(&link->ring, length);
        if (!bytes)
            return AETHER_BUSY;
        if (!fill(source, bytes, length))
            return AETHER_FAULT;
        link->shared_tx[link->ring.posted % AETHER_LINK_RING_PACKETS] =
            (struct tx){
                .length = length, .complete = complete, .context = target};
        aether_link_ring_push(&link->ring, bytes, length, AETHER_LINK_TX);
        return AETHER_OK;
    }
    if (!fill(source, link->bytes, length))
        return AETHER_FAULT;
    struct tx *tx = umalloc(sizeof(*tx));
    if (!tx)
        return AETHER_NO_MEMORY;
    *tx = (struct tx){.next = link->pending,
                      .cookie = ++link->cookie,
                      .length = length,
                      .complete = complete,
                      .context = target};
    int r = aether_link_send_frame(link->provider, AETHER_LINK_TX, tx->cookie,
                                   link->bytes, length);
    if (!r)
        link->pending = tx;
    else
        ufree(tx);
    return r;
}

static bool reserve_rx(struct external_link *link, size_t length) {
    if (length <= link->rx_capacity)
        return true;
    void *buffer = urealloc(link->rx, length);
    if (!buffer)
        return false;
    link->rx = buffer;
    link->rx_capacity = length;
    return true;
}

static int receive_ring(struct external_link *link) {
    struct aether_link_ring *ring = &link->ring;
    int done = aether_link_ring_reap_count(ring);
    int count = aether_link_ring_available(ring);
    if (done < 0 || count < 0)
        return AETHER_INVALID;
    while (done-- > 0) {
        struct tx *tx =
            &link->shared_tx[ring->reaped % AETHER_LINK_RING_PACKETS];
        int status = aether_link_ring_reap(ring) ? AETHER_FAULT : AETHER_OK;
        tx->complete(tx->context, status, status ? 0 : tx->length);
    }
    while (count-- > 0) {
        struct aether_link_packet packet;
        if (aether_link_ring_peek(ring, 0, &packet))
            return AETHER_INVALID;
        const uint8_t *bytes = ring->peer->bytes + packet.offset;
        if (packet.operation == AETHER_LINK_RX) {
            if (packet.length < 14 || packet.length > link->info.max_frame)
                return AETHER_INVALID;
            if (link->received)
                link->received(link->context, bytes, packet.length, 0);
        } else if (packet.operation == AETHER_LINK_RX_VNET) {
            if (packet.length > NET_RECEIVE_BUDGET ||
                !reserve_rx(link, packet.length)) {
                ++link->iface->rx_errors;
            } else {
                /* Offload decoding needs a private, writable snapshot. */
                memcpy(link->rx, bytes, packet.length);
                if (!net_link_receive_vnet(link->iface, link->rx, packet.length,
                                           link->info.max_frame))
                    ++link->iface->rx_errors;
            }
        } else {
            return AETHER_INVALID;
        }
        aether_link_ring_complete(ring, AETHER_OK);
    }
    return AETHER_OK;
}

static int receive(struct external_link *link,
                   const struct aether_completion *c, aether_handle_t mem) {
    struct aether_link_message msg;
    if (c->sender_program != link->owner || aether_link_decode(c, &msg) ||
        c->offset)
        return AETHER_INVALID;
    if (msg.operation == AETHER_LINK_BUFFER && !msg.status &&
        link->ring.local) {
        int r = aether_link_ring_map(&link->ring, c, mem);
        return r ? r : aether_link_ring_offer(&link->ring, link->provider);
    }
    if (msg.operation == AETHER_LINK_RX) {
        if (link->ring.local || c->flags != AETHER_COMPLETION_MEMORY || !mem ||
            c->length < 14 || c->length > link->info.max_frame || msg.status)
            return AETHER_INVALID;
        uint32_t n = (uint32_t)c->length;
        int r = aether_memory_read(mem, 0, link->bytes, n);
        if (!r && link->received)
            link->received(link->context, link->bytes, n, 0);
        return r;
    }
    if (msg.operation == AETHER_LINK_RX_VNET) {
        if (link->ring.local || c->flags != AETHER_COMPLETION_MEMORY || !mem ||
            msg.status)
            return AETHER_INVALID;
        if (c->length < sizeof(struct aether_link_vnet_header) ||
            c->length > NET_RECEIVE_BUDGET ||
            !reserve_rx(link, (size_t)c->length)) {
            ++link->iface->rx_errors;
            return AETHER_OK;
        }
        int result = aether_memory_read(mem, 0, link->rx, (size_t)c->length);
        if (!result &&
            !net_link_receive_vnet(link->iface, link->rx, (size_t)c->length,
                                   link->info.max_frame))
            ++link->iface->rx_errors;
        return result;
    }
    if (mem || c->flags || c->length)
        return AETHER_INVALID;
    if (msg.operation == AETHER_LINK_KICK && link->ring.peer && !msg.status)
        return AETHER_OK;
    if (msg.operation == AETHER_LINK_READY && !msg.status) {
        if (link->iface->awaiting_provider) {
            link->iface->awaiting_provider = false;
            net_link_notify(link->service, &link->iface->netif, NET_LINK_ADDED);
        }
        return AETHER_OK;
    }
    if (msg.operation == AETHER_LINK_STATE && !msg.status) {
        link->info.link_up = (msg.flags & AETHER_LINK_CARRIER) != 0;
        return AETHER_OK;
    }
    if (msg.operation != AETHER_LINK_TX_DONE || msg.status > 0)
        return AETHER_INVALID;
    for (struct tx **slot = &link->pending; *slot; slot = &(*slot)->next) {
        struct tx *tx = *slot;
        if (tx->cookie != c->cookie)
            continue;
        *slot = tx->next;
        tx->complete(tx->context, msg.status, msg.status ? 0 : tx->length);
        ufree(tx);
        return AETHER_OK;
    }
    return AETHER_INVALID;
}

static int poll(void *context) {
    struct external_link *link = context;
    int r = aether_channel_status(link->provider);
    if (r)
        return r;
    /* Bound the time spent on one adapter per stack iteration. */
    for (unsigned i = 0; i < link->mapping->capacity; ++i) {
        struct aether_completion c;
        aether_handle_t mem = 0;
        r = aether_queue_receive(link->queue, link->mapping, &c, &mem);
        if (r == AETHER_BUSY)
            break;
        if (!r)
            r = receive(link, &c, mem);
        if (mem)
            (void)aether_destroy_handle(mem);
        if (r)
            return r;
    }
    return link->ring.peer ? receive_ring(link) : AETHER_OK;
}

static void set_rx(void *context, net_device_rx_callback callback, void *arg) {
    struct external_link *link = context;
    link->received = callback;
    link->context = arg;
}

static void get_info(void *context, struct net_device_info *info) {
    *info = ((struct external_link *)context)->info;
}

static void kick(void *context) {
    struct external_link *link = context;
    if (link->ring.peer)
        (void)aether_link_ring_kick(&link->ring, link->provider);
}
static void release_rx(void *context, uint16_t slot) {
    (void)context;
    (void)slot;
}

static void stop(void *context) {
    struct external_link *link = context;
    if (link->session) {
        (void)aether_channel_close(link->session);
        (void)aether_destroy_handle(link->session);
    }
    if (link->mapping)
        (void)aether_unmap(0, (uintptr_t)link->mapping,
                           link->mapping->mapping_size);
    if (link->queue)
        (void)aether_destroy_handle(link->queue);
    if (link->provider)
        (void)aether_destroy_handle(link->provider);
    ufree(link->rx);
    if (link->ring.local) {
        for (uint32_t n = link->ring.reaped; n != link->ring.posted; ++n) {
            struct tx *tx = &link->shared_tx[n % AETHER_LINK_RING_PACKETS];
            tx->complete(tx->context, AETHER_CLOSED, 0);
        }
        aether_link_ring_close(&link->ring);
    }
    ufree(link->shared_tx);
    while (link->pending) {
        struct tx *tx = link->pending;
        link->pending = tx->next;
        tx->complete(tx->context, AETHER_CLOSED, 0);
        ufree(tx);
    }
}

static const struct net_device_ops external_ops = {.transmit_fill = transmit,
                                                   .poll = poll,
                                                   .set_rx_callback = set_rx,
                                                   .get_info = get_info,
                                                   .kick = kick,
                                                   .release_rx = release_rx,
                                                   .stop = stop,
                                                   .destroy = ufree};

aether_handle_t net_link_queue(const struct net_device *device) {
    if (device->ops != &external_ops || device->failed)
        return 0;
    const struct external_link *link = device->context;
    return link->queue;
}

bool net_link_owned(const struct net_service *service, uint32_t index,
                    uint64_t owner, const char name[16]) {
    for (const struct net_interface *iface = service->interfaces; iface;
         iface = iface->next) {
        if (netif_get_index(&iface->netif) != index || iface->retired ||
            iface->device.ops != &external_ops || iface->device.failed)
            continue;
        const struct external_link *link = iface->device.context;
        char actual[6] = {0};
        net_netif_name(&iface->netif, actual);
        size_t length = strnlen(actual, sizeof(actual));
        return link->owner == owner && link->info.wireless &&
               strnlen(name, 16) == length && !memcmp(name, actual, length);
    }
    return false;
}

static int create(struct net_service *s, struct net_interface *iface,
                  const struct aether_link_message *msg, uint64_t owner) {
    if (!msg->index || !msg->mtu || msg->mtu > UINT16_MAX - 18U ||
        (msg->mac[0] & 1) || !memcmp(msg->mac, (uint8_t[6]){0}, 6))
        return AETHER_INVALID;
    usnprintf(iface->source, sizeof(iface->source), "link/%llx/%x",
              (unsigned long long)owner, msg->index);
    for (struct net_interface *i = s->interfaces; i; i = i->next)
        if (!memcmp(i->source, iface->source, sizeof(i->source)))
            return AETHER_EXISTS;
    struct external_link *link = ucalloc(1, sizeof(*link) + msg->mtu + 18U);
    if (!link)
        return AETHER_NO_MEMORY;
    iface->device = (struct net_device){.context = link, .ops = &external_ops};
    iface->awaiting_provider = (msg->flags & AETHER_LINK_DEFER_PUBLISH) != 0;
    link->service = s;
    link->iface = iface;
    link->owner = owner;
    link->info.mtu = (uint16_t)msg->mtu;
    link->info.max_frame = msg->mtu + 18U;
    link->info.wireless = (msg->flags & AETHER_LINK_WIRELESS) != 0;
    link->info.link_up = (msg->flags & AETHER_LINK_CARRIER) != 0;
    memcpy(link->info.mac, msg->mac, 6);
    int64_t h = aether_queue_create(AETHER_QUEUE_FAST_CAPACITY);
    if (h < 0)
        return (int)h;
    link->queue = (aether_handle_t)h;
    h = aether_queue_map(link->queue, 0, 0);
    if (h < 0)
        return (int)h;
    link->mapping = (const void *)(uintptr_t)h;
    h = aether_channel_create(link->queue);
    if (h < 0)
        return (int)h;
    link->session = (aether_handle_t)h;
    if (msg->flags & AETHER_LINK_SHARED) {
        link->shared_tx = ucalloc(AETHER_LINK_RING_PACKETS, sizeof(struct tx));
        if (link->shared_tx && aether_link_ring_create(&link->ring)) {
            ufree(link->shared_tx);
            link->shared_tx = NULL;
        }
    }
    return AETHER_OK;
}

void net_link_attach(struct net_service *s, const struct aether_completion *c,
                     aether_handle_t provider) {
    struct aether_link_message msg;
    if (!provider)
        return;
    if (c->flags != AETHER_COMPLETION_CHANNEL || c->length || c->offset ||
        aether_link_decode(c, &msg) || msg.operation != AETHER_LINK_ATTACH ||
        msg.status || !c->sender_program) {
        (void)aether_destroy_handle(provider);
        return;
    }
    struct net_interface *iface = ucalloc(1, sizeof(*iface));
    int r =
        iface ? create(s, iface, &msg, c->sender_program) : AETHER_NO_MEMORY;
    struct external_link *link = iface ? iface->device.context : NULL;
    if (!r) {
        /* Transmit returns BUSY during startup so lwIP frames queue behind
         * the attach response on the new provider channel. */
        r = net_interface_start(s, iface);
    }
    msg.status = r;
    if (!r) {
        msg.index = netif_get_index(&iface->netif);
        net_netif_name(&iface->netif, msg.name);
        msg.flags |= AETHER_LINK_VNET;
        msg.flags &= ~(AETHER_LINK_SHARED | AETHER_LINK_SHARED_REPLY);
        if (link->ring.local)
            msg.flags |= AETHER_LINK_SHARED_REPLY;
        msg.receive_pages = NET_RECEIVE_BUDGET / AETHER_PAGE_SIZE;
    }
    int sent = aether_link_send(provider, msg, c->cookie, r ? 0 : link->session,
                                r ? 0 : AETHER_RIGHT_WRITE, 0);
    if (r) {
        (void)aether_destroy_handle(provider);
        if (iface) {
            net_device_stop(&iface->device);
            ufree(iface);
        }
    } else {
        link->provider = provider;
        if (sent)
            net_interface_remove(s, iface);
    }
}
