#include "wifi.h"
#include "netserver.h"
#include <aether/string.h>
#include <aether/format.h>
#include <aether/genl.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/wireless.h>
#include <linux/errno.h>
#include <linux/nl80211.h>

/* Each driver process has its own Linux netlink namespace. Map identities
 * at the boundary, leaving cfg80211 in charge of the command and its state. */
struct wifi_link {
    struct wifi_link *next;
    uint32_t host, local, phy, host_phy;
    bool notify_mapped;
    char name[16];
};
struct outstanding {
    struct outstanding *next;
    struct nlmsghdr header;
};
struct mirror {
    struct mirror *next;
    uint64_t token, client_token;
    bool closing;
    struct outstanding *acks;
};
struct provider {
    struct provider *next;
    uint64_t owner, tag;
    aether_handle_t requests, replies;
    struct wifi_link *links;
    struct mirror *mirrors;
    struct nlmsghdr *family;
};
struct part {
    struct part *next;
    struct provider *provider;
};
struct dump {
    struct dump *next;
    struct part *waiting;
    uint64_t token;
    struct nlmsghdr request;
    int error;
};
static struct provider *providers;
static struct dump *dumps;
static aether_handle_t queue;
static const struct aether_queue_header *mapping;
static uint64_t next_tag = 1, next_phy, next_mirror = 1;

int64_t net_wifi_start(void) {
    int64_t q = aether_queue_create(AETHER_QUEUE_FAST_CAPACITY);
    if (q < 0)
        return q;
    int64_t address = aether_queue_map((aether_handle_t)q, 0, 0);
    if (address < 0) {
        (void)aether_destroy_handle((aether_handle_t)q);
        return address;
    }
    queue = (aether_handle_t)q;
    mapping = (const void *)(uintptr_t)address;
    return aether_channel_create(queue);
}

int64_t net_wifi_register(uint64_t owner, aether_handle_t requests) {
    if (!queue || !owner || !requests)
        return AETHER_INVALID;
    if (!next_tag)
        return AETHER_LIMIT;
    struct provider *p = ucalloc(1, sizeof(*p));
    if (!p)
        return AETHER_NO_MEMORY;
    int64_t ch = aether_channel_create_tagged(queue, next_tag);
    if (ch < 0) {
        ufree(p);
        return ch;
    }
    int64_t reply = aether_duplicate_handle(
        (aether_handle_t)ch, 0, AETHER_RIGHT_TRANSFER | AETHER_RIGHT_WRITE);
    if (reply < 0) {
        (void)aether_destroy_handle((aether_handle_t)ch);
        ufree(p);
        return reply;
    }
    *p = (struct provider){.next = providers,
                           .owner = owner,
                           .tag = next_tag++,
                           .requests = requests,
                           .replies = (aether_handle_t)ch};
    providers = p;
    return reply;
}
struct aether_queue_wait net_wifi_observe(void) {
    return (struct aether_queue_wait){
        queue, mapping ? aether_queue_sequence(mapping) : 0};
}

static int notify_link(struct net_service *service, struct wifi_link *link,
                       bool mapped) {
    return net_wifi_event(service, AETHER_NET_WIFI_LINK, link->host,
                          link->host_phy, mapped, NULL, 0);
}

void net_wifi_snapshot(struct net_service *service) {
    for (struct provider *p = providers; p; p = p->next)
        for (struct wifi_link *l = p->links; l; l = l->next)
            (void)notify_link(service, l, true);
}

static int deliver(uint64_t token, uint32_t group, const void *bytes,
                   size_t length) {
    return net_wifi_event(net_active_service(), AETHER_NET_WIFI_EVENT, token,
                          group, 0, bytes, length);
}

static struct wifi_link *lookup(struct provider *p, bool phy, bool host,
                                uint32_t id) {
    for (struct wifi_link *l = p->links; l; l = l->next) {
        uint32_t value =
            phy ? (host ? l->host_phy : l->phy) : (host ? l->host : l->local);
        if (value == id)
            return l;
    }
    return NULL;
}
static void unmap_link(struct provider *p, uint32_t index) {
    struct wifi_link **at = &p->links;
    while (*at && (*at)->local != index)
        at = &(*at)->next;
    if (*at) {
        struct wifi_link *l = *at;
        *at = l->next;
        (void)notify_link(net_active_service(), l, false);
        ufree(l);
    }
}
static int map_link(struct net_service *service, struct provider *p,
                    const struct aether_wifi_message *m) {
    if (!m->host_index || !m->ifindex || !m->name[0] ||
        m->name[sizeof(m->name) - 1] ||
        !net_link_owned(service, m->host_index, p->owner, m->name))
        return AETHER_INVALID;
    for (struct provider *q = providers; q; q = q->next)
        if (lookup(q, false, true, m->host_index))
            return AETHER_EXISTS;
    struct wifi_link *phy = lookup(p, true, false, m->phy);
    if (!phy && next_phy > UINT32_MAX)
        return AETHER_LIMIT;
    struct wifi_link *l = umalloc(sizeof(*l));
    if (!l)
        return AETHER_NO_MEMORY;
    *l = (struct wifi_link){.next = p->links,
                            .host = m->host_index,
                            .notify_mapped = true,
                            .local = m->ifindex,
                            .phy = m->phy,
                            .host_phy =
                                phy ? phy->host_phy : (uint32_t)next_phy++};
    memcpy(l->name, m->name, sizeof(l->name));
    p->links = l;
    (void)notify_link(service, l, true);
    return 0;
}

/* Return -ENODEV for selectors that belong to a different namespace. A
 * wdev embeds the wiphy in its upper word; the low word belongs to cfg80211. */
static int translate(struct provider *p, struct nlmsghdr *h, bool to_linux,
                     struct nlmsghdr **translated, bool *selected) {
    struct genl_attrs attrs = genl_payload(h);
    struct nlattr *a;
    struct wifi_link *iface = NULL, *radio = NULL;
    struct nlattr *name = NULL, *phy_name = NULL;
    while ((a = genl_next(&attrs))) {
        unsigned type = a->nla_type & (uint16_t)NLA_TYPE_MASK;
        uint32_t value;
        uint64_t wdev = 0;
        if (type == NL80211_ATTR_WIPHY_NAME) {
            phy_name = a;
            continue;
        }
        if (type == NL80211_ATTR_IFNAME) {
            name = a;
            continue;
        }
        if (type != NL80211_ATTR_WIPHY && type != NL80211_ATTR_WDEV &&
            type != NL80211_ATTR_IFINDEX)
            continue;
        *selected = true;
        if (type == NL80211_ATTR_WDEV) {
            if (!genl_value(a, &wdev, sizeof(wdev)))
                return -EINVAL;
            value = (uint32_t)(wdev >> 32);
        } else if (!genl_value(a, &value, sizeof(value)))
            return -EINVAL;
        struct wifi_link *l =
            lookup(p, type != NL80211_ATTR_IFINDEX, to_linux, value);
        if (!l)
            return -ENODEV;
        if (type == NL80211_ATTR_IFINDEX)
            iface = l;
        else
            radio = l;
        if (iface && radio && iface->phy != radio->phy)
            return -ENODEV;
    }
    if (attrs.invalid)
        return -EINVAL;
    /* The translated name may need more room than the private Linux name. */
    size_t name_len =
        (!to_linux && name && iface) ? strlen(iface->name) + 1 : 0;
    char label[sizeof("phy4294967295")];
    size_t label_len = 0;
    if (!to_linux && phy_name && radio) {
        usnprintf(label, sizeof(label), "phy%u", radio->host_phy);
        label_len = strlen(label) + 1;
    }
    size_t size = h->nlmsg_len;
    if (name_len)
        size = size - (size_t)NLA_ALIGN(name->nla_len) +
               ((sizeof(*a) + name_len + 3U) & ~(size_t)3U);
    if (label_len)
        size = size - (size_t)NLA_ALIGN(phy_name->nla_len) +
               ((sizeof(*a) + label_len + 3U) & ~(size_t)3U);
    if (size > UINT32_MAX)
        return -EMSGSIZE;
    struct nlmsghdr *out = ucalloc(1, size);
    if (!out)
        return -ENOMEM;
    size_t pos = NLMSG_HDRLEN + GENL_HDRLEN;
    memcpy(out, h, pos);
    out->nlmsg_len = (uint32_t)size;
    attrs = genl_payload(h);
    while ((a = genl_next(&attrs))) {
        struct nlattr *b = (void *)((uint8_t *)out + pos);
        if (label_len && a == phy_name) {
            b->nla_type = a->nla_type;
            b->nla_len = (uint16_t)(sizeof(*a) + label_len);
            memcpy(b + 1, label, label_len);
        } else if (name_len && a == name) {
            b->nla_type = a->nla_type;
            b->nla_len = (uint16_t)(sizeof(*a) + name_len);
            memcpy(b + 1, iface->name, name_len);
        } else {
            memcpy(b, a, a->nla_len);
            unsigned type = a->nla_type & (uint16_t)NLA_TYPE_MASK;
            if (type == NL80211_ATTR_IFINDEX) {
                uint32_t id = to_linux ? iface->local : iface->host;
                memcpy(b + 1, &id, sizeof(id));
            } else if (type == NL80211_ATTR_WIPHY ||
                       type == NL80211_ATTR_WDEV) {
                uint32_t phy = to_linux ? radio->phy : radio->host_phy;
                if (type == NL80211_ATTR_WIPHY)
                    memcpy(b + 1, &phy, sizeof(phy));
                else {
                    uint64_t id;
                    memcpy(&id, a + 1, sizeof(id));
                    id = ((uint64_t)phy << 32) | (uint32_t)id;
                    memcpy(b + 1, &id, sizeof(id));
                }
            }
        }
        pos += (size_t)NLA_ALIGN(b->nla_len);
    }
    *translated = out;
    return 0;
}

static int ack(uint64_t token, const struct nlmsghdr *req, int error) {
    struct {
        struct nlmsghdr h;
        struct nlmsgerr e;
    } msg = {.h = {.nlmsg_len = sizeof(msg),
                   .nlmsg_type = NLMSG_ERROR,
                   .nlmsg_flags = NLM_F_CAPPED,
                   .nlmsg_seq = req->nlmsg_seq,
                   .nlmsg_pid = req->nlmsg_pid},
             .e = {.error = error, .msg = *req}};
    return deliver(token, 0, &msg, sizeof(msg));
}
static struct dump **find_dump(uint64_t token, uint32_t seq) {
    struct dump **d = &dumps;
    while (*d && ((*d)->token != token || (*d)->request.nlmsg_seq != seq))
        d = &(*d)->next;
    return d;
}
static void done(struct dump **at, bool notify) {
    struct dump *d = *at;
    if (notify) {
        struct {
            struct nlmsghdr h;
            int status;
        } m = {.h = {.nlmsg_len = sizeof(m),
                     .nlmsg_type = NLMSG_DONE,
                     .nlmsg_flags = NLM_F_MULTI,
                     .nlmsg_seq = d->request.nlmsg_seq,
                     .nlmsg_pid = d->request.nlmsg_pid},
               .status = d->error};
        if (m.status)
            m.h.nlmsg_flags |= NLM_F_DUMP_INTR;
        (void)deliver(d->token, 0, &m, sizeof(m));
    }
    while (d->waiting) {
        struct part *n = d->waiting;
        d->waiting = n->next;
        ufree(n);
    }
    *at = d->next;
    ufree(d);
}
static void finish_part(struct dump *d, struct provider *p, int error) {
    struct part **at = &d->waiting;
    while (*at && (*at)->provider != p)
        at = &(*at)->next;
    if (*at) {
        struct part *n = *at;
        *at = n->next;
        ufree(n);
    }
    if (error)
        d->error = error;
}

static struct mirror *mirror_of(struct provider *p, uint64_t token,
                                bool client) {
    for (struct mirror *m = p->mirrors; m; m = m->next)
        if (client ? (!m->closing && m->client_token == token)
                   : m->token == token)
            return m;
    return NULL;
}
static void free_mirror(struct mirror **slot, bool disconnected) {
    struct mirror *m = *slot;
    *slot = m->next;
    while (m->acks) {
        struct outstanding *a = m->acks;
        m->acks = a->next;
        if (disconnected && !m->closing)
            (void)ack(m->client_token, &a->header, -ENODEV);
        ufree(a);
    }
    ufree(m);
}

static void dispatch(struct provider *p, struct aether_wifi_message m,
                     void *buf, size_t len) {
    struct mirror *mirror = mirror_of(p, m.socket, false);
    if (m.socket && (!mirror || mirror->closing))
        return;
    uint64_t token = mirror ? mirror->client_token : 0;
    size_t off = 0;
    while (off < len) {
        struct nlmsghdr *h = (void *)((uint8_t *)buf + off);
        if (len - off < sizeof(*h) || h->nlmsg_len < sizeof(*h) ||
            h->nlmsg_len > len - off ||
            (size_t)NLMSG_ALIGN((size_t)h->nlmsg_len) > len - off)
            return;
        off += (size_t)NLMSG_ALIGN((size_t)h->nlmsg_len);
        if (mirror && h->nlmsg_type == NLMSG_ERROR) {
            struct outstanding **a = &mirror->acks;
            while (*a && (*a)->header.nlmsg_seq != h->nlmsg_seq)
                a = &(*a)->next;
            if (*a) {
                struct outstanding *old = *a;
                *a = old->next;
                if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr)))
                    ((struct nlmsgerr *)NLMSG_DATA(h))->msg = old->header;
                ufree(old);
            }
        }
        struct dump **job = find_dump(token, h->nlmsg_seq);
        if (*job &&
            (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR)) {
            int32_t status = -EPROTO;
            if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(status)))
                memcpy(&status, NLMSG_DATA(h), sizeof(status));
            if (h->nlmsg_type == NLMSG_ERROR && !status)
                continue;
            if ((h->nlmsg_flags & NLM_F_DUMP_INTR) && !status)
                status = -EINTR;
            finish_part(*job, p, status);
            if (!(*job)->waiting)
                done(job, true);
            continue;
        }
        struct nlmsghdr *mapped = NULL;
        if (h->nlmsg_type == AETHER_WIFI_FAMILY) {
            bool selected = false;
            if (translate(p, h, false, &mapped, &selected))
                continue;
            h = mapped;
        }
        (void)deliver(token, m.group, h, h->nlmsg_len);
        ufree(mapped);
    }
}
static void drop(struct provider **at) {
    struct provider *p = *at;
    *at = p->next;
    for (struct dump **d = &dumps; *d;) {
        for (struct part *n = (*d)->waiting; n; n = n->next)
            if (n->provider == p) {
                finish_part(*d, p, -ENODEV);
                break;
            }
        if (!(*d)->waiting)
            done(d, true);
        else
            d = &(*d)->next;
    }
    while (p->mirrors)
        free_mirror(&p->mirrors, true);
    while (p->links)
        unmap_link(p, p->links->local);
    (void)aether_channel_close(p->replies);
    (void)aether_destroy_handle(p->replies);
    (void)aether_destroy_handle(p->requests);
    ufree(p->family);
    ufree(p);
}
/* A native provider holds a management factory capability. Its return
 * channel is also the channel to which this handshake sends the reply. */
static void register_provider(const struct aether_completion *c,
                              aether_handle_t requests) {
    struct aether_wifi_message control;
    if (c->control_length != sizeof(control) || !requests ||
        c->flags != AETHER_COMPLETION_CHANNEL || c->offset || c->length ||
        !c->sender_program) {
        if (requests)
            (void)aether_destroy_handle(requests);
        return;
    }
    memcpy(&control, c->control, sizeof(control));
    if (control.operation != AETHER_WIFI_REGISTER ||
        control.version != AETHER_WIFI_VERSION) {
        (void)aether_destroy_handle(requests);
        return;
    }
    int64_t reply = net_wifi_register(c->sender_program, requests);
    control.flags = reply < 0 ? (uint32_t)reply : 0;
    struct aether_message response = {
        .capability = reply < 0 ? 0 : (aether_handle_t)reply,
        .rights = reply < 0 ? 0 : AETHER_RIGHT_WRITE,
        .control_length = sizeof(control)};
    memcpy(response.control, &control, sizeof(control));
    int sent = aether_channel_send(requests, &response);
    if (reply > 0) {
        (void)aether_destroy_handle((aether_handle_t)reply);
        if (sent != AETHER_OK)
            drop(&providers);
    } else {
        (void)aether_destroy_handle(requests);
    }
}

bool net_wifi_poll(struct net_service *service) {
    if (!queue)
        return false;
    bool work = false;
    for (unsigned n = 0; n < mapping->capacity; n++) {
        struct aether_completion c;
        aether_handle_t mem = 0;
        if (aether_queue_receive(queue, mapping, &c, &mem))
            break;
        work = true;
        if (c.tag == 0) {
            register_provider(&c, mem);
            continue;
        }
        struct provider *p = providers;
        while (p && (p->tag != c.tag || p->owner != c.sender_program))
            p = p->next;
        struct aether_wifi_message m;
        if (p && !aether_wifi_decode(&c, &m)) {
            if (m.operation == AETHER_WIFI_MAP && !mem)
                (void)map_link(service, p, &m);
            else if (m.operation == AETHER_WIFI_UNMAP && !mem)
                unmap_link(p, m.ifindex);
            else if (mem && c.length >= sizeof(struct nlmsghdr) &&
                     c.length <= AETHER_NET_TRANSFER_MAX) {
                struct nlmsghdr *h = umalloc((size_t)c.length);
                if (h && !aether_memory_read(mem, 0, h, (size_t)c.length)) {
                    if (m.operation == AETHER_WIFI_FAMILY_INFO &&
                        h->nlmsg_len == c.length &&
                        h->nlmsg_type == GENL_ID_CTRL) {
                        ufree(p->family);
                        p->family = h;
                        h = NULL;
                    } else if ((m.operation == AETHER_WIFI_REPLY && m.socket &&
                                !m.group) ||
                               (m.operation == AETHER_WIFI_MULTICAST &&
                                !m.socket && m.group))
                        dispatch(p, m, h, (size_t)c.length);
                }
                ufree(h);
            }
        }
        if (mem)
            (void)aether_destroy_handle(mem);
    }
    for (struct provider **at = &providers; *at;) {
        struct provider *p = *at;
        if (aether_channel_status(p->requests)) {
            drop(at);
            work = true;
            continue;
        }
        for (struct wifi_link *l = p->links; p->family && l; l = l->next) {
            if (l->notify_mapped &&
                !aether_wifi_send(p->requests,
                                  (struct aether_wifi_message){
                                      .operation = AETHER_WIFI_MAPPED,
                                      .host_index = l->host,
                                      .ifindex = l->local},
                                  NULL, 0)) {
                l->notify_mapped = false;
                work = true;
            }
        }
        for (struct mirror **slot = &p->mirrors; *slot;) {
            struct mirror *m = *slot;
            if (m->closing &&
                aether_wifi_send(
                    p->requests,
                    (struct aether_wifi_message){.operation = AETHER_WIFI_CLOSE,
                                                 .socket = m->token},
                    NULL, 0) != AETHER_BUSY) {
                free_mirror(slot, false);
                work = true;
            } else
                slot = &m->next;
        }
        at = &p->next;
    }
    return work;
}
void net_wifi_close(uint64_t token) {
    if (!token)
        return;
    for (struct provider *p = providers; p; p = p->next) {
        struct mirror *m = mirror_of(p, token, true);
        if (m)
            m->closing = true;
    }
    for (struct dump **d = &dumps; *d;)
        if ((*d)->token == token)
            done(d, false);
        else
            d = &(*d)->next;
}

void net_wifi_reset(void) {
    for (struct provider *p = providers; p; p = p->next)
        for (struct mirror *m = p->mirrors; m; m = m->next)
            m->closing = true;
    while (dumps)
        done(&dumps, false);
}

int net_wifi_request(uint64_t token, uint32_t port, uint32_t flags,
                     struct nlmsghdr *h) {
    if (!token || h->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
        return AETHER_INVALID;
    h->nlmsg_pid = port;
    bool dumping = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    struct dump *d = NULL;
    if (dumping) {
        if (*find_dump(token, h->nlmsg_seq))
            return ack(token, h, -EBUSY);
        d = ucalloc(1, sizeof(*d));
        if (!d)
            return AETHER_NO_MEMORY;
        d->request = *h;
        d->token = token;
    }
    bool sent = false;
    int error = -ENODEV;
    for (struct provider *p = providers; p; p = p->next) {
        if (!p->family || !p->links)
            continue;
        struct nlmsghdr *mapped = NULL;
        bool selected = false;
        int r = translate(p, h, true, &mapped, &selected);
        if (r == -ENODEV)
            continue;
        if (r) {
            error = r;
            break;
        }
        struct part *n = d ? umalloc(sizeof(*n)) : NULL;
        if (d && !n) {
            ufree(mapped);
            error = -ENOMEM;
            break;
        }
        struct mirror *m = mirror_of(p, token, true);
        struct mirror *fresh = NULL;
        if (!m && next_mirror) {
            fresh = ucalloc(1, sizeof(*fresh));
            m = fresh;
            if (m) {
                m->client_token = token;
                m->token = next_mirror++;
            }
        }
        bool wants_ack = !d && (h->nlmsg_flags & NLM_F_ACK);
        struct outstanding *a = wants_ack ? umalloc(sizeof(*a)) : NULL;
        if (!m || (wants_ack && !a)) {
            ufree(fresh);
            ufree(a);
            ufree(n);
            ufree(mapped);
            error = -ENOMEM;
            break;
        }
        r = aether_wifi_send(
            p->requests,
            (struct aether_wifi_message){.operation = AETHER_WIFI_REQUEST,
                                         .socket = m->token,
                                         .port = port,
                                         .flags = flags},
            mapped, mapped->nlmsg_len);
        ufree(mapped);
        if (r) {
            ufree(fresh);
            ufree(a);
            ufree(n);
            error = r == AETHER_BUSY ? -EAGAIN : -ENODEV;
            break;
        }
        if (fresh) {
            fresh->next = p->mirrors;
            p->mirrors = fresh;
        }
        if (a) {
            *a = (struct outstanding){.next = m->acks, .header = *h};
            m->acks = a;
        }
        if (n) {
            *n = (struct part){.provider = p, .next = d->waiting};
            d->waiting = n;
        }
        sent = true;
        error = 0;
        if (!dumping || selected)
            break;
    }
    if (!sent) {
        ufree(d);
        return ack(token, h, error);
    }
    if (d) {
        d->error = error;
        d->next = dumps;
        dumps = d;
    }
    return 0;
}

const struct nlmsghdr *net_wifi_family(void) {
    for (struct provider *p = providers; p; p = p->next)
        if (p->family && p->links)
            return p->family;
    return NULL;
}
