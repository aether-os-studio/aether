#define _GNU_SOURCE
#include "net.h"
#include "native.h"
#include "genl.h"
#include "host-thread.h"
#include <aether/net-link.h>
#include <aether/ambus.h>
#include <aether/syscall.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <lkl.h>

#define RETRY_NS UINT64_C(1000000)
#define SCAN_NS UINT64_C(250000000)

struct interface {
    struct interface *next;
    struct aether_link_message identity;
    aether_handle_t queue, endpoint, session;
    const struct aether_queue_header *mapping;
    int packet;
    bool seen, carrier, mapped;
    bool publish, ready, rx_ready;
    char host_name[sizeof(((struct aether_link_message *)0)->name)];
    uint32_t host_index;
    size_t capacity, rx_capacity, header_size;
    uint8_t *rx;
    uint32_t rx_size, tx_size;
    uint64_t tx_cookie;
    int tx_status;
    bool tx_ack;
    uint8_t tx[];
};

struct lcompat_net {
    lkl_thread_t thread, packet_thread;
    aether_handle_t management;
    int control;
    int packet_poll, packet_stop;
    aether_handle_t packet_queue, packet_notify;
    const struct aether_queue_header *packet_events;
    atomic_bool stopping, packet_failed;
    bool wireless_only;
    struct wifi_relay *relay;
    struct interface *interfaces;
};

static void notify_packets(struct lcompat_net *net) {
    /* A full queue already guarantees another pass over the sockets. */
    const struct aether_message ready = {0};
    (void)aether_channel_send(net->packet_notify, &ready);
}

static void watch_packets(void *arg) {
    struct lcompat_net *net = arg;
    for (;;) {
        struct lkl_epoll_event event;
        int n = (int)lkl_sys_epoll_wait(net->packet_poll, &event, 1, -1);
        if (n == -LKL_EINTR)
            continue;
        if (n <= 0) {
            atomic_store(&net->packet_failed, true);
            notify_packets(net);
            return;
        }
        if (!event.data)
            return;
        notify_packets(net);
    }
}

static void close_packet_events(struct lcompat_net *net) {
    if (net->packet_thread) {
        const uint64_t stop = 1;
        (void)lkl_sys_write(net->packet_stop, (const char *)&stop,
                            sizeof(stop));
        aether_lkl_thread_join(net->packet_thread);
    }
    if (net->packet_stop >= 0)
        lkl_sys_close((unsigned int)net->packet_stop);
    if (net->packet_poll >= 0)
        lkl_sys_close((unsigned int)net->packet_poll);
    if (net->packet_notify)
        (void)aether_destroy_handle(net->packet_notify);
    if (net->packet_events)
        (void)aether_unmap(0, (uintptr_t)net->packet_events,
                           net->packet_events->mapping_size);
    if (net->packet_queue)
        (void)aether_destroy_handle(net->packet_queue);
}

static int open_packet_events(struct lcompat_net *net) {
    net->packet_poll = (int)lkl_sys_epoll_create1(0);
    if (net->packet_poll < 0)
        return net->packet_poll;
    net->packet_stop = (int)lkl_sys_eventfd2(0, 0);
    if (net->packet_stop < 0)
        return net->packet_stop;
    struct lkl_epoll_event stop = {.events = LKL_EPOLLIN};
    int r = (int)lkl_sys_epoll_ctl(net->packet_poll, LKL_EPOLL_CTL_ADD,
                                   net->packet_stop, &stop);
    if (r)
        return r;
    /* One pending notification is enough to make the worker drain packets. */
    int64_t h = aether_queue_create(2);
    if (h < 0)
        return -ENOMEM;
    net->packet_queue = (aether_handle_t)h;
    h = aether_queue_map(net->packet_queue, 0, 0);
    if (h < 0)
        return -ENOMEM;
    net->packet_events = (const void *)(uintptr_t)h;
    h = aether_channel_create(net->packet_queue);
    if (h < 0)
        return -ENOMEM;
    net->packet_notify = (aether_handle_t)h;
    net->packet_thread = aether_lkl_thread_create(watch_packets, net);
    return net->packet_thread ? 0 : -ENOMEM;
}

static int inspect(int fd, const char *name, struct aether_link_message *id,
                   short *flags) {
    struct ifreq req = {0};
    size_t n = strlen(name);
    if (n >= IFNAMSIZ)
        return -ENAMETOOLONG;
    memcpy(req.ifr_name, name, n + 1);
    long r = lkl_sys_ioctl(fd, SIOCGIFHWADDR, (unsigned long)&req);
    if (r < 0 || req.ifr_hwaddr.sa_family != ARPHRD_ETHER)
        return r < 0 ? (int)r : -EAFNOSUPPORT;
    memcpy(id->mac, req.ifr_hwaddr.sa_data, ETH_ALEN);
    r = lkl_sys_ioctl(fd, SIOCGIFINDEX, (unsigned long)&req);
    if (r < 0)
        return (int)r;
    id->index = (uint32_t)req.ifr_ifindex;
    r = lkl_sys_ioctl(fd, SIOCGIFMTU, (unsigned long)&req);
    if (r < 0)
        return (int)r;
    if (req.ifr_mtu <= 0 || req.ifr_mtu > UINT16_MAX - ETH_HLEN - 4)
        return -EMSGSIZE;
    id->mtu = (uint32_t)req.ifr_mtu;
    char path[sizeof("/sys/class/net//phy80211") + IFNAMSIZ];
    usnprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", name);
    long phy = lkl_sys_open(path, LKL_O_DIRECTORY | LKL_O_RDONLY, 0);
    if (phy >= 0) {
        id->flags |= AETHER_LINK_WIRELESS | AETHER_LINK_DEFER_PUBLISH;
        lkl_sys_close((unsigned int)phy);
    }
    r = lkl_sys_ioctl(fd, SIOCGIFFLAGS, (unsigned long)&req);
    if (!r) {
        *flags = req.ifr_flags;
        if (req.ifr_flags & IFF_RUNNING)
            id->flags |= AETHER_LINK_CARRIER;
    }
    return (int)r;
}

static int bring_up(int fd, const char *name, short flags) {
    if (flags & IFF_UP)
        return 0;
    struct ifreq req = {.ifr_flags = flags | IFF_UP};
    memcpy(req.ifr_name, name, strlen(name) + 1); /* inspect checked IFNAMSIZ */
    return (int)lkl_sys_ioctl(fd, SIOCSIFFLAGS, (unsigned long)&req);
}

static void close_link(struct interface *i) {
    if (i->endpoint) {
        (void)aether_channel_close(i->endpoint);
        (void)aether_destroy_handle(i->endpoint);
    }
    if (i->mapping)
        (void)aether_unmap(0, (uintptr_t)i->mapping, i->mapping->mapping_size);
    if (i->queue)
        (void)aether_destroy_handle(i->queue);
    if (i->session)
        (void)aether_destroy_handle(i->session);
    if (i->packet >= 0)
        lkl_sys_close((unsigned int)i->packet);
    ufree(i->rx);
    ufree(i);
}

/* Only the factory knows the reply endpoint during this handshake. */
static int connect_link(struct interface *i, aether_handle_t factory) {
    int64_t h = aether_queue_create(AETHER_QUEUE_FAST_CAPACITY);
    if (h < 0)
        return -ENOMEM;
    i->queue = (aether_handle_t)h;
    h = aether_queue_map(i->queue, 0, 0);
    if (h < 0)
        return -ENOMEM;
    i->mapping = (const void *)(uintptr_t)h;
    h = aether_channel_create(i->queue);
    if (h < 0)
        return -ENOMEM;
    i->endpoint = (aether_handle_t)h;
    int r = aether_link_send(factory, i->identity, 1, i->endpoint,
                             AETHER_RIGHT_WRITE, 0);
    if (r)
        return -EAGAIN;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(500000000);
    struct aether_completion c;
    do {
        r = aether_queue_receive(i->queue, i->mapping, &c, &i->session);
        if (r == AETHER_BUSY)
            (void)aether_queue_wait(i->queue, i->mapping, deadline);
    } while (r == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    struct aether_link_message ack;
    if (r || aether_link_decode(&c, &ack) || c.cookie != 1 ||
        ack.operation != AETHER_LINK_ATTACH || ack.status ||
        c.flags != AETHER_COMPLETION_CHANNEL || !i->session)
        return -ENOTCONN;
    i->host_index = ack.index;
    memcpy(i->host_name, ack.name, sizeof(i->host_name));
    if (i->host_name[sizeof(i->host_name) - 1])
        return -EPROTO;
    i->rx_capacity = i->capacity;
    if (ack.flags & AETHER_LINK_VNET) {
        i->header_size = sizeof(struct aether_link_vnet_header);
        i->rx_capacity = (size_t)ack.receive_pages * AETHER_PAGE_SIZE;
        if (i->rx_capacity < i->capacity + i->header_size)
            return -EPROTO;
        int on = 1;
        r = (int)lkl_sys_setsockopt(i->packet, SOL_PACKET, PACKET_VNET_HDR,
                                    (char *)&on, sizeof(on));
        if (r < 0)
            return r;
    }
    i->rx = umalloc(i->rx_capacity);
    return i->rx ? 0 : -ENOMEM;
}

static int open_link(struct lcompat_net *net,
                     const struct aether_link_message *id) {
    int64_t factory = ambus_resolve(net->management, AETHER_LINK_SERVICE,
                                    UINT64_C(100000000));
    if (factory <= 0)
        return lcompat_errno(factory);
    size_t capacity = id->mtu + ETH_HLEN + 4;
    struct interface *i = ucalloc(
        1, sizeof(*i) + capacity + sizeof(struct aether_link_vnet_header));
    int r = -ENOMEM;
    if (!i)
        goto out;
    i->identity = *id;
    i->seen = true;
    i->carrier = (id->flags & AETHER_LINK_CARRIER) != 0;
    i->rx_ready = true;
    i->capacity = capacity;
    i->packet = (int)lkl_sys_socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK, 0);
    r = i->packet;
    if (r < 0)
        goto out;
    int yes = 1;
    r = (int)lkl_sys_setsockopt(i->packet, SOL_PACKET, PACKET_IGNORE_OUTGOING,
                                (char *)&yes, sizeof(yes));
    if (r < 0)
        goto out;
    struct sockaddr_ll addr = {.sll_family = AF_PACKET,
                               .sll_protocol = __builtin_bswap16(ETH_P_ALL),
                               .sll_ifindex = (int)id->index};
    r = (int)lkl_sys_bind(i->packet, (struct lkl_sockaddr *)&addr,
                          sizeof(addr));
    if (r < 0)
        goto out;
    struct lkl_epoll_event packet = {.events = LKL_EPOLLIN | LKL_EPOLLET,
                                     .data = 1};
    r = (int)lkl_sys_epoll_ctl(net->packet_poll, LKL_EPOLL_CTL_ADD, i->packet,
                               &packet);
    if (r < 0)
        goto out;
    r = connect_link(i, (aether_handle_t)factory);
    if (!r) {
        i->next = net->interfaces;
        net->interfaces = i;
        i = NULL;
    }
out:
    if (i)
        close_link(i);
    (void)aether_destroy_handle((aether_handle_t)factory);
    return r;
}

static int publish_radio(struct lcompat_net *net, struct interface *i,
                         const char *name) {
    char path[sizeof("/sys/class/net//phy80211/index") + IFNAMSIZ];
    usnprintf(path, sizeof(path), "/sys/class/net/%s/phy80211/index", name);
    int fd = (int)lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0)
        return fd;
    char text[sizeof("4294967295\n")];
    long n = lkl_sys_read(fd, text, sizeof(text) - 1);
    lkl_sys_close((unsigned)fd);
    if (n <= 0)
        return -ENODEV;
    text[n] = 0;
    const char *end;
    uint32_t phy;
    if (!lcompat_decimal(text, &end, &phy) || (*end && *end != '\n'))
        return -EPROTO;
    int ret = net->relay ? 0 : wifi_relay_create(net->management, &net->relay);
    if (!ret)
        ret = wifi_relay_map(net->relay, i->identity.index, i->host_index,
                             (uint32_t)phy, i->host_name);
    if (!ret)
        i->mapped = true;
    return ret;
}

static void reset_radio(struct lcompat_net *net) {
    wifi_relay_free(net->relay);
    net->relay = NULL;
    for (struct interface *i = net->interfaces; i; i = i->next)
        i->mapped = false;
}

static int discover(struct lcompat_net *net, int fd) {
    int r = 0;
    struct lkl_dir *dir = lkl_opendir("/sys/class/net", &r);
    if (!dir)
        return r;
    for (struct interface *i = net->interfaces; i; i = i->next)
        i->seen = false;
    int error = 0;
    struct lkl_linux_dirent64 *entry;
    while ((entry = lkl_readdir(dir))) {
        if (entry->d_name[0] == '.')
            continue;
        struct aether_link_message id = {.operation = AETHER_LINK_ATTACH};
        short flags;
        if (inspect(fd, entry->d_name, &id, &flags))
            continue;
        bool wireless = (id.flags & AETHER_LINK_WIRELESS) != 0;
        if (net->wireless_only && !wireless)
            continue;
        struct interface *i = net->interfaces;
        while (i && i->identity.index != id.index)
            i = i->next;
        if (i) {
            /* A changed MAC/MTU requires a new stack interface and buffers. */
            i->seen = i->identity.mtu == id.mtu &&
                      !memcmp(i->identity.mac, id.mac, ETH_ALEN) &&
                      !aether_channel_status(i->session);
            i->identity.flags = id.flags;
        } else {
            r = wireless ? 0 : bring_up(fd, entry->d_name, flags);
            if (!r)
                r = open_link(net, &id);
            if (r) {
                error = r;
                continue;
            }
            i = net->interfaces;
        }
        if (!i->seen || !wireless)
            continue;
        /* IFF_UP can load runtime firmware or fail while rfkill is active.
         * Publish the interface with its nl80211 mapping first. */
        r = 0;
        if (!i->mapped)
            r = publish_radio(net, i, entry->d_name);
        else if (i->ready)
            r = bring_up(fd, entry->d_name, flags);
        if (r)
            error = r;
    }
    r = lkl_errdir(dir);
    lkl_closedir(dir);
    return r ? r : error;
}

static int pull_tx(struct interface *i) {
    struct aether_completion c;
    aether_handle_t memory = 0;
    int r = aether_queue_receive(i->queue, i->mapping, &c, &memory);
    if (r == AETHER_BUSY)
        return 0;
    struct aether_link_message msg;
    if (r || aether_link_decode(&c, &msg) || msg.operation != AETHER_LINK_TX ||
        msg.status || c.flags != AETHER_COMPLETION_MEMORY || !memory ||
        c.offset || c.length < ETH_HLEN || c.length > i->capacity ||
        aether_memory_read(memory, 0, i->tx + i->header_size,
                           (size_t)c.length)) {
        r = -EPROTO;
    } else {
        i->tx_size = (uint32_t)c.length;
        i->tx_cookie = c.cookie;
        r = 1;
    }
    if (memory)
        (void)aether_destroy_handle(memory);
    return r;
}

static int forward(struct interface *i) {
    if (i->publish) {
        int r = aether_link_send(
            i->session,
            (struct aether_link_message){.operation = AETHER_LINK_READY}, 0, 0,
            0, 0);
        if (r)
            return r == AETHER_BUSY ? 0 : -ENOTCONN;
        i->publish = false;
        i->ready = true;
    }
    bool carrier = (i->identity.flags & AETHER_LINK_CARRIER) != 0;
    if (i->carrier != carrier) {
        struct aether_link_message state = {.operation = AETHER_LINK_STATE,
                                            .flags = i->identity.flags};
        int r = aether_link_send(i->session, state, 0, 0, 0, 0);
        if (!r)
            i->carrier = carrier;
        else if (r != AETHER_BUSY)
            return -ENOTCONN;
    }
    int work = 0;
    if (!i->tx_size && !i->tx_ack) {
        work = pull_tx(i);
        if (work < 0)
            return work;
    }
    if (i->tx_size) {
        size_t length = i->tx_size + i->header_size;
        long n = lkl_sys_send(i->packet, i->tx, length, MSG_DONTWAIT);
        if (n != -LKL_EAGAIN && n != -LKL_EINTR && n != -LKL_ENOBUFS) {
            i->tx_status = n == (long)length ? AETHER_OK : AETHER_FAULT;
            i->tx_size = 0;
            i->tx_ack = true;
        }
    }
    if (i->tx_ack) {
        struct aether_link_message ack = {.operation = AETHER_LINK_TX_DONE,
                                          .status = i->tx_status};
        int r = aether_link_send(i->session, ack, i->tx_cookie, 0, 0, 0);
        if (!r) {
            i->tx_ack = false;
            work = 1;
        } else if (r != AETHER_BUSY)
            return -ENOTCONN;
    }
    if (!i->rx_size && i->rx_ready) {
        long n = lkl_sys_recv(i->packet, (char *)i->rx, i->rx_capacity,
                              MSG_DONTWAIT | MSG_TRUNC);
        if (n == -LKL_EAGAIN || n == -LKL_ENETDOWN) {
            i->rx_ready = false;
            return work;
        }
        /* AF_PACKET consumes frames whose offload cannot be encoded. */
        if (n == -LKL_EINTR || (n == -LKL_EINVAL && i->header_size))
            return 1;
        if (n < 0)
            return (int)n;
        if ((size_t)n < ETH_HLEN + i->header_size || (size_t)n > i->rx_capacity)
            return 1;
        i->rx_size = (uint32_t)n;
    }
    if (!i->rx_size)
        return work;
    const struct aether_link_vnet_header *header = (const void *)i->rx;
    bool offload =
        i->header_size &&
        (header->type || (header->flags & AETHER_LINK_VNET_NEEDS_CSUM));
    size_t skip = offload ? 0 : i->header_size;
    if (!offload && i->rx_size - skip > i->capacity) {
        i->rx_size = 0;
        return 1;
    }
    int r = aether_link_send_frame(
        i->session, offload ? AETHER_LINK_RX_VNET : AETHER_LINK_RX, 0,
        i->rx + skip, (uint32_t)(i->rx_size - skip));
    if (r)
        return r == AETHER_BUSY ? work : -EIO;
    i->rx_size = 0;
    return 1;
}

static void run(void *arg) {
    struct lcompat_net *net = arg;
    int last_error = 0;
    uint64_t next_scan = 0, next_radio = 0;
    while (!atomic_load(&net->stopping)) {
        bool poll_packets = atomic_load(&net->packet_failed);
        bool packets_ready = false;
        if (aether_queue_pending(net->packet_events)) {
            struct aether_completion notice;
            aether_handle_t unused;
            packets_ready = !aether_queue_receive(
                net->packet_queue, net->packet_events, &notice, &unused);
        }
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= next_scan) {
            int r = discover(net, net->control);
            if (r && last_error != r)
                lcompat_log("lcompat: network interface discovery failed (%d)",
                            r);
            last_error = r;
            next_scan = now + SCAN_NS;
        }
        bool work = false;
        /* Idle nl80211 sockets need only the control loop's polling cadence. */
        if (net->relay && now >= next_radio) {
            uint32_t mapped_host = 0;
            int r = wifi_relay_poll(net->relay, &mapped_host);
            if (mapped_host)
                for (struct interface *i = net->interfaces; i; i = i->next)
                    if (i->host_index == mapped_host)
                        i->publish = true;
            if (r < 0)
                reset_radio(net);
            else
                work = r > 0;
            next_radio = work ? now : now + RETRY_NS;
        }
        for (struct interface **slot = &net->interfaces; *slot;) {
            struct interface *i = *slot;
            i->rx_ready |= packets_ready || poll_packets;
            int r = i->seen ? forward(i) : -ENODEV;
            if (r < 0) {
                *slot = i->next;
                if (i->mapped &&
                    wifi_relay_unmap(net->relay, i->identity.index))
                    reset_radio(net);
                close_link(i);
            } else {
                work |= r > 0;
                slot = &i->next;
            }
        }
        if (!work) {
            struct aether_queue_wait waits[AETHER_WAIT_MAX_QUEUES] = {
                {net->packet_queue, AETHER_QUEUE_WAIT_NEXT}};
            size_t count = 1;
            uint64_t deadline = next_scan;
            if (net->relay && next_radio < deadline)
                deadline = next_radio;
            bool retry = poll_packets && net->interfaces;
            for (struct interface *i = net->interfaces; i; i = i->next) {
                /* Writable sockets and remote queue space have no wake here. */
                if (!i->tx_size && !i->tx_ack && count < AETHER_WAIT_MAX_QUEUES)
                    waits[count++] = (struct aether_queue_wait){
                        i->queue, AETHER_QUEUE_WAIT_NEXT};
                else
                    retry = true;
                bool carrier = (i->identity.flags & AETHER_LINK_CARRIER) != 0;
                retry |= i->rx_size || i->publish || i->carrier != carrier;
            }
            if (retry && now + RETRY_NS < deadline)
                deadline = now + RETRY_NS;
            (void)aether_wait_queues(waits, count, deadline);
        }
    }
    wifi_relay_free(net->relay);
    while (net->interfaces) {
        struct interface *i = net->interfaces;
        net->interfaces = i->next;
        close_link(i);
    }
    lkl_sys_close((unsigned int)net->control);
}

int lcompat_net_start(aether_handle_t management, bool wireless_only,
                      struct lcompat_net **out) {
    if (!management)
        return -EACCES;
    struct lcompat_net *net = ucalloc(1, sizeof(*net));
    if (!net)
        return -ENOMEM;
    atomic_init(&net->stopping, false);
    atomic_init(&net->packet_failed, false);
    net->wireless_only = wireless_only;
    net->management = management;
    net->packet_poll = -1;
    net->packet_stop = -1;
    net->control = (int)lkl_sys_socket(AF_INET, SOCK_DGRAM, 0);
    if (net->control < 0) {
        int error = net->control;
        ufree(net);
        return error;
    }
    int r = open_packet_events(net);
    if (!r) {
        net->thread = aether_lkl_thread_create(run, net);
        if (!net->thread)
            r = -ENOMEM;
    }
    if (r) {
        close_packet_events(net);
        lkl_sys_close((unsigned int)net->control);
        ufree(net);
        return r;
    }
    *out = net;
    return 0;
}

void lcompat_net_stop(struct lcompat_net *net) {
    if (net) {
        atomic_store(&net->stopping, true);
        notify_packets(net);
        aether_lkl_thread_join(net->thread);
        close_packet_events(net);
        ufree(net);
    }
}
