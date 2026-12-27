#include "usb.h"
#include "native.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <aether/usb-service.h>
#include <linux/usbip.h>
#include <lkl.h>

/* USB/IP's fixed network-order header. The only peer is the local Linux
 * vhci_hcd, connected through a socket pair inside this driver process. */
enum { CMD_SUBMIT = 1, CMD_UNLINK, RET_SUBMIT, RET_UNLINK };
struct wire {
    uint32_t command, sequence, device, in, ep;
    union {
        struct {
            uint32_t flags, length, start, packets, interval;
            uint8_t setup[8];
        } submit;
        struct {
            uint32_t status, actual;
        } result;
        uint32_t unlink_sequence;
    };
};
_Static_assert(sizeof(struct wire) == 48, "USB/IP header size");

enum stage { QUEUED, ACTIVE, ZERO_PACKET, DONE };
struct urb {
    struct urb *next;
    uint32_t sequence, unlink_sequence, length, actual, flags;
    bool in, unlinking, cancel_sent, needs_zero, sending_zero;
    uint8_t endpoint, type;
    struct usb_setup setup;
    size_t offset;
    enum stage stage;
    int status;
    uint8_t payload[];
};

struct lcompat_usb {
    struct usb_client client;
    struct urb *requests, **tail, *incoming;
    struct wire header;
    size_t received;
    int socket;
};

static int linux_error(int status) {
    switch (status) {
    case AETHER_OK:
        return 0;
    case AETHER_BUSY:
        return -EAGAIN;
    case AETHER_CLOSED:
    case AETHER_NOT_FOUND:
        return -ENODEV;
    case AETHER_NO_MEMORY:
        return -ENOMEM;
    case AETHER_TIMED_OUT:
        return -ETIMEDOUT;
    case AETHER_INTERRUPTED:
        return -ECONNRESET;
    case USB_STALL:
        return -EPIPE;
    case USB_BABBLE:
        return -EOVERFLOW;
    default:
        return -EIO;
    }
}

static int send_bytes(int fd, const void *data, size_t length) {
    const char *p = data;
    while (length) {
        long n = lkl_sys_write(fd, p, length);
        if (n == -LKL_EINTR)
            continue;
        if (n <= 0)
            return n ? (int)n : -EPIPE;
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

static int reply(int fd, uint32_t op, uint32_t seq, int status,
                 uint32_t actual) {
    struct wire w = {.command = __builtin_bswap32(op),
                     .sequence = __builtin_bswap32(seq),
                     .result = {.status = __builtin_bswap32((uint32_t)status),
                                .actual = __builtin_bswap32(actual)}};
    return send_bytes(fd, &w, sizeof(w));
}

static int unlink_urb(struct lcompat_usb *bus, const struct wire *w) {
    uint32_t seq = __builtin_bswap32(w->sequence);
    for (struct urb *u = bus->requests; u; u = u->next) {
        if (u->sequence != __builtin_bswap32(w->unlink_sequence) ||
            u->unlinking)
            continue;
        u->unlinking = true;
        u->unlink_sequence = seq;
        if (u->stage != ACTIVE)
            u->stage = DONE;
        return 0;
    }
    return reply(bus->socket, RET_UNLINK, seq, 0, 0);
}

static int new_urb(struct lcompat_usb *bus, const struct wire *w) {
    uint32_t len = __builtin_bswap32(w->submit.length);
    uint32_t ep = __builtin_bswap32(w->ep);
    bool in = w->in != 0;
    if (ep > USB_ENDPOINT_NUMBER || __builtin_bswap32(w->in) > 1 ||
        len > bus->client.buffer.size || w->submit.packets != 0)
        return -EPROTO;
    struct urb *u = ucalloc(1, sizeof(*u) + (in ? 0 : len));
    if (!u)
        return -ENOMEM;
    u->sequence = __builtin_bswap32(w->sequence);
    u->flags = __builtin_bswap32(w->submit.flags);
    u->in = in;
    u->length = len;
    u->endpoint = (uint8_t)(ep && in ? ep | USB_DIR_IN : ep);
    if (!ep) {
        const uint8_t *s = w->submit.setup;
        u->setup = (struct usb_setup){s[0], s[1], usb_get_le16(s + 2),
                                      usb_get_le16(s + 4), usb_get_le16(s + 6)};
    } else {
        const struct usb_configuration *c = &bus->client.configuration;
        u->status = -ENOENT;
        for (size_t i = 0; i < c->endpoint_count; ++i) {
            const struct usb_endpoint *e = &c->endpoints[i];
            if (e->address != u->endpoint)
                continue;
            u->type = e->type;
            u->status = e->type == USB_ISOCHRONOUS ? -EOPNOTSUPP : 0;
            u->needs_zero = !in && e->type == USB_BULK &&
                            (u->flags & USBIP_URB_ZERO_PACKET) && len &&
                            e->max_packet && len % e->max_packet == 0;
            break;
        }
    }
    bus->incoming = u;
    return 0;
}

/* Keep partial headers and OUT data across polls. Never block the thread
 * that must also deliver IN completions. A complete packet is queued FIFO. */
static int read_packet(struct lcompat_usb *bus) {
    struct urb *u = bus->incoming;
    size_t total = u ? u->length : sizeof(bus->header);
    uint8_t *p = u ? u->payload : (uint8_t *)&bus->header;
    long n =
        lkl_sys_recvfrom(bus->socket, p + bus->received, total - bus->received,
                         LKL_MSG_DONTWAIT, NULL, NULL);
    if (n == -LKL_EAGAIN || n == -LKL_EINTR)
        return 0;
    if (n <= 0)
        return n ? (int)n : -EPIPE;
    bus->received += (size_t)n;
    if (bus->received < total)
        return 1;
    bus->received = 0;
    if (!u) {
        const struct wire *w = &bus->header;
        if (__builtin_bswap32(w->command) == CMD_UNLINK) {
            int err = unlink_urb(bus, w);
            return err ? err : 1;
        }
        if (__builtin_bswap32(w->command) != CMD_SUBMIT)
            return -EPROTO;
        int err = new_urb(bus, w);
        if (err)
            return err;
        u = bus->incoming;
        if (!u->in && u->length)
            return 1;
    }
    *bus->tail = u;
    bus->tail = &u->next;
    bus->incoming = NULL;
    return 1;
}

static void completed(void *context, int status, uint32_t actual) {
    struct urb *u = context;
    if (status == AETHER_BUSY && !u->unlinking && !actual) {
        u->stage = u->sending_zero ? ZERO_PACKET : QUEUED;
        return;
    }
    u->status = linux_error(status);
    u->actual += actual;
    if (u->needs_zero && !u->status && !u->unlinking && actual == u->length) {
        u->needs_zero = false;
        u->stage = ZERO_PACKET;
    } else {
        u->stage = DONE;
    }
}

/* Find a free contiguous DMA range and preserve order on each endpoint.
 * A completed IN transfer owns its bytes until the reply has been written. */
static bool reserve(struct lcompat_usb *bus, struct urb *u, size_t length) {
    for (struct urb *q = bus->requests; q != u; q = q->next)
        if (q->endpoint == u->endpoint)
            return false;
    size_t offset = 0;
    while (length <= bus->client.buffer.size - offset) {
        size_t next = offset;
        for (struct urb *q = bus->requests; q; q = q->next) {
            if (q == u || q->stage == QUEUED || !q->length)
                continue;
            if (offset + length > q->offset && offset < q->offset + q->length &&
                next < q->offset + q->length)
                next = q->offset + q->length;
        }
        if (next == offset) {
            u->offset = offset;
            return true;
        }
        offset = next;
    }
    return false;
}

static void submit(struct lcompat_usb *bus, struct urb *u) {
    struct usb_client *c = &bus->client;
    size_t length = u->stage == ZERO_PACKET ? 0 : u->length;
    if (u->stage == QUEUED && !reserve(bus, u, length))
        return;
    u->sending_zero = u->stage == ZERO_PACKET;
    /* Aether already selected the physical configuration and alternate zero.
     * Only acknowledge settings the bus actually applied. */
    const struct usb_setup *s = &u->setup;
    if (u->status ||
        (u->type == USB_CONTROL &&
         ((s->request_type == 0 && s->request == USB_SET_CONFIGURATION) ||
          (s->request_type == 1 && s->request == USB_SET_INTERFACE)))) {
        bool configured = !s->length && s->value == c->configuration.value &&
                          s->request == USB_SET_CONFIGURATION;
        if (s->request == USB_SET_INTERFACE && !s->length && s->value == 0)
            for (size_t i = 0; i < c->configuration.interface_count; ++i)
                configured |= c->configuration.interfaces[i].number == s->index;
        if (!u->status && !configured)
            u->status = -EPIPE;
        u->stage = DONE;
        return;
    }
    uint8_t *dma = (void *)c->buffer.mapping;
    if (!u->in && length)
        memcpy(dma + u->offset, u->payload, length);
    int sent;
    if (u->type == USB_CONTROL && s->request_type == 2 &&
        s->request == USB_CLEAR_FEATURE && !s->length && !s->value)
        sent = usb_client_clear_halt(c, (uint8_t)s->index, completed, u);
    else {
        struct usb_transfer transfer = {
            .buffer = &c->buffer,
            .offset = u->offset,
            .length = (uint32_t)length,
            .endpoint = u->endpoint,
            .type = u->type,
            .flags = (u->flags & USBIP_URB_SHORT_NOT_OK) ? 0 : USB_SHORT_OK,
            /* vhci sends CMD_UNLINK if the Linux submitter times out. */
            .timeout_ms = 0,
            .setup = *s};
        sent = usb_client_submit(c, &transfer, completed, u);
    }
    if (sent == AETHER_OK)
        u->stage = ACTIVE;
    else if (sent != AETHER_BUSY) {
        u->status = linux_error(sent);
        u->stage = DONE;
    }
}

static int service_requests(struct lcompat_usb *bus) {
    for (struct urb **link = &bus->requests; *link;) {
        struct urb *u = *link;
        if (u->stage == ACTIVE && u->unlinking && !u->cancel_sent) {
            int r = usb_client_cancel(&bus->client, u);
            if (r != AETHER_OK && r != AETHER_BUSY && r != AETHER_NOT_FOUND)
                return linux_error(r);
            u->cancel_sent = r != AETHER_BUSY;
        }
        if (u->stage == QUEUED || u->stage == ZERO_PACKET)
            submit(bus, u);
        if (u->stage != DONE) {
            link = &u->next;
            continue;
        }
        int r;
        if (u->unlinking)
            r = reply(bus->socket, RET_UNLINK, u->unlink_sequence, -ECONNRESET,
                      0);
        else {
            r = reply(bus->socket, RET_SUBMIT, u->sequence, u->status,
                      u->actual);
            if (!r && u->in && u->actual)
                r = send_bytes(bus->socket,
                               (uint8_t *)bus->client.buffer.mapping +
                                   u->offset,
                               u->actual);
        }
        if (r)
            return r;
        *link = u->next;
        if (!*link)
            bus->tail = link;
        ufree(u);
    }
    return 0;
}

int lcompat_usb_poll(struct lcompat_usb *bus) {
    int r = linux_error(usb_client_poll(&bus->client));
    if (r)
        return r;
    /* Alternate between the two queues even under continuous submissions. */
    r = read_packet(bus);
    if (r < 0)
        return r;
    int sent = service_requests(bus);
    return sent ? sent : r;
}

void lcompat_usb_detach(struct lcompat_usb *bus) {
    if (!bus)
        return;
    if (bus->socket >= 0) {
        (void)lkl_sys_shutdown(bus->socket, 2);
        lkl_sys_close(bus->socket);
    }
    usb_client_close(&bus->client);
    while (bus->requests) {
        struct urb *next = bus->requests->next;
        ufree(bus->requests);
        bus->requests = next;
    }
    ufree(bus->incoming);
    ufree(bus);
}

int lcompat_usb_attach(aether_handle_t endpoint, struct lcompat_usb **out) {
    struct lcompat_usb *bus = ucalloc(1, sizeof(*bus));
    if (!bus)
        return -ENOMEM;
    bus->socket = -1;
    bus->tail = &bus->requests;
    int r = linux_error(usb_client_open(&bus->client, endpoint));
    if (r)
        goto failed;
    int pair[2];
    r = (int)lkl_sys_socketpair(LKL_AF_UNIX, LKL_SOCK_STREAM, 0, pair);
    if (r < 0)
        goto failed;
    bus->socket = pair[0];
    int fd = (int)lkl_sys_open("/sys/devices/platform/vhci_hcd.0/attach",
                               LKL_O_WRONLY, 0);
    r = fd;
    if (fd >= 0) {
        char arg[64];
        /* Linux reserves speed 4 for Wireless USB. Each process owns port 0. */
        unsigned int speed = bus->client.speed +
                             (bus->client.speed >= USB_SPEED_SUPER ? 1U : 0U);
        int n = usnprintf(arg, sizeof(arg), "0 %d 1 %u", pair[1], speed);
        r = send_bytes(fd, arg, (size_t)n);
        lkl_sys_close(fd);
    }
    lkl_sys_close(pair[1]);
    if (r < 0)
        goto failed;
    *out = bus;
    return 0;
failed:
    lcompat_usb_detach(bus);
    return r;
}
