#include "genl.h"
#include "native.h"
#include <aether/genl.h>
#include <aether/ambus.h>
#include <aether/syscall.h>
#include <aether/wireless.h>
#include <errno.h>
#include <lkl.h>
#include "socket.h"

struct peer {
    struct peer *next;
    uint64_t token;
    int fd;
    uint32_t port;
};
struct group {
    struct group *next;
    uint32_t local, published;
};
struct wifi_relay {
    aether_handle_t queue, endpoint, reply;
    const struct aether_queue_header *mapping;
    int events, family;
    struct peer *peers;
    struct group *groups;
    struct __lkl__user_cap_data_struct caps[_LKL_LINUX_CAPABILITY_U32S_3];
    struct aether_wifi_message pending;
    void *bytes;
    size_t length;
};

struct control_header {
    size_t length;
    int level;
    int type;
};

#define CONTROL_ALIGN(size)                                                    \
    (((size) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))

static int open_socket(void) {
    int fd = (int)lkl_sys_socket(
        LKL_AF_NETLINK, LKL_SOCK_RAW | LKL_SOCK_NONBLOCK, NETLINK_GENERIC);
    if (fd < 0)
        return fd;
    struct sockaddr_nl kernel = {.nl_family = LKL_AF_NETLINK};
    int r = (int)lkl_sys_connect(fd, (struct lkl_sockaddr *)&kernel,
                                 sizeof(kernel));
    int on = 1;
    if (!r)
        r = (int)lkl_sys_setsockopt(fd, LKL_SOL_NETLINK, NETLINK_CAP_ACK,
                                    (char *)&on, sizeof(on));
    if (r < 0) {
        lkl_sys_close((unsigned)fd);
        return r;
    }
    return fd;
}

/* Linux checks both the socket creator's and the sender's capabilities.
 * Each host thread has its own Linux task credentials. Restrict its effective
 * set for socket creation and for each send, then restore it for driver work.
 */
static int restrict_caps(struct wifi_relay *r, bool admin) {
    struct __lkl__user_cap_header_struct h = {
        .version = _LKL_LINUX_CAPABILITY_VERSION_3};
    struct __lkl__user_cap_data_struct caps[_LKL_LINUX_CAPABILITY_U32S_3];
    memcpy(caps, r->caps, sizeof(caps));
    for (size_t n = 0; n < sizeof(caps) / sizeof(caps[0]); n++)
        caps[n].effective = 0;
    if (admin)
        caps[LKL_CAP_NET_ADMIN / 32].effective =
            r->caps[LKL_CAP_NET_ADMIN / 32].effective &
            (1U << (LKL_CAP_NET_ADMIN % 32));
    return (int)lkl_sys_capset(&h, caps);
}
static int restore(struct wifi_relay *r) {
    struct __lkl__user_cap_header_struct h = {
        .version = _LKL_LINUX_CAPABILITY_VERSION_3};
    return (int)lkl_sys_capset(&h, r->caps);
}

static int subscribe(struct wifi_relay *r, struct nlmsghdr *family) {
    struct nlattr *groups =
        genl_attr(genl_payload(family), CTRL_ATTR_MCAST_GROUPS);
    struct nlattr *id = genl_attr(genl_payload(family), CTRL_ATTR_FAMILY_ID);
    if (!groups || !id || id->nla_len != sizeof(*id) + sizeof(uint16_t))
        return -EPROTO;
    uint16_t published = AETHER_WIFI_FAMILY;
    memcpy(id + 1, &published, sizeof(published));
    struct genl_attrs list = genl_nested(groups);
    struct nlattr *entry;
    uint32_t ordinal = 0;
    while ((entry = genl_next(&list))) {
        struct nlattr *attr =
            genl_attr(genl_nested(entry), CTRL_ATTR_MCAST_GRP_ID);
        uint32_t local;
        if (!genl_value(attr, &local, sizeof(local)))
            return -EPROTO;
        int ret = (int)lkl_sys_setsockopt(r->events, LKL_SOL_NETLINK,
                                          NETLINK_ADD_MEMBERSHIP,
                                          (char *)&local, sizeof(local));
        if (ret < 0)
            return ret;
        struct group *g = umalloc(sizeof(*g));
        if (!g)
            return -ENOMEM;
        *g = (struct group){
            .next = r->groups, .local = local, .published = ++ordinal};
        r->groups = g;
        memcpy(attr + 1, &g->published, sizeof(g->published));
    }
    return list.invalid ? -EPROTO : 0;
}

int wifi_relay_create(aether_handle_t management, struct wifi_relay **out) {
    struct wifi_relay *r = ucalloc(1, sizeof(*r));
    if (!r)
        return -ENOMEM;
    r->events = open_socket();
    struct nlmsghdr *desc = NULL;
    int err = r->events;
    if (err < 0)
        goto fail;
    int on = 1;
    err = (int)lkl_sys_setsockopt(r->events, LKL_SOL_NETLINK, NETLINK_PKTINFO,
                                  (char *)&on, sizeof(on));
    if (err < 0)
        goto fail;
    r->family = lcompat_wifi_family(r->events, &desc);
    err = r->family;
    if (err < 0)
        goto fail;
    err = subscribe(r, desc);
    if (err < 0)
        goto fail;
    struct __lkl__user_cap_header_struct h = {
        .version = _LKL_LINUX_CAPABILITY_VERSION_3};
    err = (int)lkl_sys_capget(&h, r->caps);
    if (err < 0)
        goto fail;
    err = -ENOMEM;
    int64_t obj = aether_queue_create(AETHER_QUEUE_FAST_CAPACITY);
    if (obj < 0)
        goto fail;
    r->queue = (aether_handle_t)obj;
    obj = aether_queue_map(r->queue, 0, 0);
    if (obj < 0)
        goto fail;
    r->mapping = (const void *)(uintptr_t)obj;
    obj = aether_channel_create(r->queue);
    if (obj < 0)
        goto fail;
    r->endpoint = (aether_handle_t)obj;
    int64_t factory =
        ambus_resolve(management, AETHER_WIFI_SERVICE, UINT64_C(100000000));
    if (factory < 0) {
        err = lcompat_errno(factory);
        goto fail;
    }
    obj = aether_wifi_connect((aether_handle_t)factory, r->endpoint, r->queue,
                              r->mapping);
    (void)aether_destroy_handle((aether_handle_t)factory);
    if (obj <= 0) {
        err = obj < 0 ? lcompat_errno(obj) : -EIO;
        goto fail;
    }
    r->reply = (aether_handle_t)obj;
    err = aether_wifi_send(r->reply,
                           (struct aether_wifi_message){
                               .operation = AETHER_WIFI_FAMILY_INFO},
                           desc, desc->nlmsg_len)
              ? -EIO
              : 0;
    if (!err) {
        *out = r;
        ufree(desc);
        return 0;
    }
fail:
    ufree(desc);
    wifi_relay_free(r);
    return err;
}

int wifi_relay_map(struct wifi_relay *r, uint32_t local, uint32_t host,
                   uint32_t phy, const char *name) {
    struct aether_wifi_message m = {.operation = AETHER_WIFI_MAP,
                                    .host_index = host,
                                    .ifindex = local,
                                    .phy = phy};
    if (strlen(name) >= sizeof(m.name))
        return -EINVAL;
    memcpy(m.name, name, strlen(name) + 1);
    return aether_wifi_send(r->reply, m, NULL, 0) ? -EAGAIN : 0;
}
int wifi_relay_unmap(struct wifi_relay *r, uint32_t index) {
    return aether_wifi_send(
        r->reply,
        (struct aether_wifi_message){.operation = AETHER_WIFI_UNMAP,
                                     .ifindex = index},
        NULL, 0);
}

static int reject(struct wifi_relay *r, struct aether_wifi_message m,
                  struct nlmsghdr *orig, int error) {
    struct {
        struct nlmsghdr h;
        struct nlmsgerr e;
    } *ack = ucalloc(1, sizeof(*ack));
    if (!ack)
        return -ENOMEM;
    ack->h = (struct nlmsghdr){.nlmsg_len = sizeof(*ack),
                               .nlmsg_type = NLMSG_ERROR,
                               .nlmsg_flags = NLM_F_CAPPED,
                               .nlmsg_seq = orig->nlmsg_seq,
                               .nlmsg_pid = m.port};
    ack->e.msg = *orig;
    ack->e.error = error;
    m.operation = AETHER_WIFI_REPLY;
    r->pending = m;
    r->bytes = ack;
    r->length = sizeof(*ack);
    return 0;
}

static int send_request(struct wifi_relay *r, struct aether_wifi_message m,
                        struct nlmsghdr *h, size_t size) {
    if (size < NLMSG_HDRLEN + GENL_HDRLEN || h->nlmsg_len != size ||
        h->nlmsg_type != AETHER_WIFI_FAMILY ||
        !(h->nlmsg_flags & NLM_F_REQUEST))
        return -EPROTO;
    struct peer *p = r->peers;
    while (p && p->token != m.socket)
        p = p->next;
    int err = 0;
    if (!p) {
        p = ucalloc(1, sizeof(*p));
        if (!p)
            return reject(r, m, h, -ENOMEM);
        err = restrict_caps(r, m.flags & AETHER_WIFI_OPEN_ADMIN);
        if (!err)
            err = open_socket();
        if (restore(r) < 0) {
            if (err >= 0)
                lkl_sys_close((unsigned)err);
            ufree(p);
            return -EPERM;
        }
        if (err < 0) {
            ufree(p);
            return reject(r, m, h, err);
        }
        *p = (struct peer){
            .next = r->peers, .token = m.socket, .fd = err, .port = m.port};
        r->peers = p;
    }
    err = restrict_caps(r, m.flags & AETHER_WIFI_SEND_ADMIN);
    if (!err) {
        h->nlmsg_type = (uint16_t)r->family;
        long sent = lkl_sys_send(p->fd, h, size, LKL_MSG_DONTWAIT);
        h->nlmsg_type = AETHER_WIFI_FAMILY;
        err = sent == (long)size ? 0 : sent < 0 ? (int)sent : -EIO;
    }
    if (restore(r) < 0)
        return -EPERM;
    return err ? reject(r, m, h, err) : 0;
}

static int receive_one(struct wifi_relay *r, struct peer *p) {
    int fd = p ? p->fd : r->events;
    char byte;
    long n = lkl_sys_recv(fd, &byte, 1,
                          LKL_MSG_DONTWAIT | LKL_MSG_PEEK | LKL_MSG_TRUNC);
    if (n == -LKL_EAGAIN || n == -LKL_EINTR)
        return 0;
    if (n < NLMSG_HDRLEN)
        return n < 0 ? (int)n : -EPROTO;
    size_t len = (size_t)n;
    void *buf = umalloc(len);
    if (!buf)
        return -ENOMEM;
    struct lkl_iovec vec = {buf, len};
    union {
        struct control_header align;
        char bytes[sizeof(struct control_header) +
                   CONTROL_ALIGN(sizeof(struct nl_pktinfo))];
    } anc;
    struct lkl_user_msghdr msg = {.msg_iov = &vec,
                                  .msg_iovlen = 1,
                                  .msg_control = &anc,
                                  .msg_controllen = sizeof(anc)};
    n = lkl_sys_recvmsg(fd, &msg, LKL_MSG_DONTWAIT);
    if (n != (long)len) {
        ufree(buf);
        return n < 0 ? (int)n : -EPROTO;
    }
    uint32_t group = 0;
    if (!p) {
        size_t used = msg.msg_controllen;
        if (used > sizeof(anc.bytes))
            used = sizeof(anc.bytes);
        for (size_t offset = 0;
             used - offset >= sizeof(struct control_header);) {
            struct control_header header;
            memcpy(&header, anc.bytes + offset, sizeof(header));
            if (header.length < sizeof(header) || header.length > used - offset)
                break;
            if (header.level == LKL_SOL_NETLINK &&
                header.type == NETLINK_PKTINFO &&
                header.length >= sizeof(header) + sizeof(struct nl_pktinfo)) {
                struct nl_pktinfo info;
                memcpy(&info, anc.bytes + offset + sizeof(header),
                       sizeof(info));
                for (struct group *g = r->groups; g; g = g->next)
                    if (g->local == info.group)
                        group = g->published;
            }
            size_t advance = CONTROL_ALIGN(header.length);
            if (advance > used - offset)
                break;
            offset += advance;
        }
        if (!group) {
            ufree(buf);
            return 1;
        }
    }
    size_t off = 0;
    while (off < len) {
        struct nlmsghdr *h = (void *)((uint8_t *)buf + off);
        if (len - off < sizeof(*h) || h->nlmsg_len < sizeof(*h) ||
            NLMSG_ALIGN(h->nlmsg_len) > len - off) {
            ufree(buf);
            return -EPROTO;
        }
        if (h->nlmsg_type == r->family)
            h->nlmsg_type = AETHER_WIFI_FAMILY;
        if (h->nlmsg_type == NLMSG_ERROR &&
            h->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
            struct nlmsgerr *e = NLMSG_DATA(h);
            if (e->msg.nlmsg_type == r->family)
                e->msg.nlmsg_type = AETHER_WIFI_FAMILY;
        }
        h->nlmsg_pid = p ? p->port : 0;
        off += NLMSG_ALIGN(h->nlmsg_len);
    }
    r->pending = (struct aether_wifi_message){
        .operation = p ? AETHER_WIFI_REPLY : AETHER_WIFI_MULTICAST,
        .socket = p ? p->token : 0,
        .group = group};
    r->bytes = buf;
    r->length = len;
    return 1;
}

static int pull(struct wifi_relay *r, uint32_t *mapped_host) {
    struct aether_completion c;
    aether_handle_t mem = 0;
    int rc = aether_queue_receive(r->queue, r->mapping, &c, &mem);
    if (rc == AETHER_BUSY)
        return 0;
    if (rc)
        return -ENOTCONN;
    struct aether_wifi_message m;
    int err = -EPROTO;
    if (!aether_wifi_decode(&c, &m)) {
        if (m.operation == AETHER_WIFI_MAPPED && !mem) {
            *mapped_host = m.host_index;
            err = 0;
        } else if (m.operation == AETHER_WIFI_CLOSE && !mem) {
            struct peer **slot = &r->peers;
            while (*slot && (*slot)->token != m.socket)
                slot = &(*slot)->next;
            if (*slot) {
                struct peer *p = *slot;
                *slot = p->next;
                lkl_sys_close((unsigned)p->fd);
                ufree(p);
            }
            err = 0;
        } else if (m.operation == AETHER_WIFI_REQUEST && mem) {
            void *buf = umalloc((size_t)c.length);
            if (!buf)
                err = -ENOMEM;
            else if (!aether_memory_read(mem, 0, buf, (size_t)c.length))
                err = send_request(r, m, buf, (size_t)c.length);
            ufree(buf);
        }
    }
    if (mem)
        (void)aether_destroy_handle(mem);
    return err ? err : 1;
}

int wifi_relay_poll(struct wifi_relay *r, uint32_t *mapped_host) {
    if (aether_channel_status(r->reply))
        return -ENOTCONN;
    int work = 0;
    if (!r->bytes) {
        work = pull(r, mapped_host);
        if (work < 0)
            return work;
    }
    for (struct peer *p = r->peers; !r->bytes && p; p = p->next) {
        int n = receive_one(r, p);
        if (n < 0)
            return n;
        work |= n;
    }
    if (!r->bytes) {
        int n = receive_one(r, NULL);
        if (n < 0)
            return n;
        work |= n;
    }
    if (r->bytes) {
        int n = aether_wifi_send(r->reply, r->pending, r->bytes, r->length);
        if (n == AETHER_BUSY)
            return work;
        if (n)
            return -ENOTCONN;
        ufree(r->bytes);
        r->bytes = NULL;
        work = 1;
    }
    return work;
}

void wifi_relay_free(struct wifi_relay *r) {
    if (!r)
        return;
    if (r->endpoint) {
        (void)aether_channel_close(r->endpoint);
        (void)aether_destroy_handle(r->endpoint);
    }
    if (r->reply)
        (void)aether_destroy_handle(r->reply);
    if (r->mapping)
        (void)aether_unmap(0, (uintptr_t)r->mapping, r->mapping->mapping_size);
    if (r->queue)
        (void)aether_destroy_handle(r->queue);
    while (r->peers) {
        struct peer *p = r->peers;
        r->peers = p->next;
        lkl_sys_close((unsigned)p->fd);
        ufree(p);
    }
    if (r->events >= 0)
        lkl_sys_close((unsigned)r->events);
    while (r->groups) {
        struct group *g = r->groups;
        r->groups = g->next;
        ufree(g);
    }
    ufree(r->bytes);
    ufree(r);
}
