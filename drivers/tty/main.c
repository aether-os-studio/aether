#include "tty.h"
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    if (peer->identity.uid && peer->identity.uid != tty.owner)
        return AETHER_DENIED;
    if (direction == DEVICE_WINDOW)
        return key == TTY_EVENTS && (peer->features & TTY_EVENTS) &&
                       capacity >= sizeof(struct tty_events)
                   ? AETHER_OK
                   : AETHER_DENIED;
    uint32_t feature = direction == DEVICE_FROM_DRIVER ? TTY_INPUT : TTY_OUTPUT;
    return key == feature && (peer->features & key) ? AETHER_OK : AETHER_DENIED;
}

static void release(void) {
    tty.focus = 0;
    if (tty.hidden) {
        if (tty.input.allocated)
            memset(tty.input.data, 0, tty.input.allocated);
        if (tty.edit.allocated)
            memset(tty.edit.data, 0, tty.edit.allocated);
        buffer_free(&tty.input);
        buffer_free(&tty.edit);
        tty.mode = tty.saved_mode;
        tty.hidden = false;
    }
}

static void disconnect(struct device_peer *peer) {
    if (tty.focus == peer->tag)
        release();
    if (tty.watcher == peer)
        tty.watcher = NULL;
}

static int flush(struct device_peer *peer) {
    struct device_lane *lane = device_lane_find(peer->lanes, TTY_OUTPUT);
    if (!lane)
        return AETHER_DENIED;
    /* One call accounts for at most the bytes already in a full lane. */
    size_t remaining = lane->capacity;
    while (remaining) {
        void *span;
        size_t size;
        int status = device_span(lane, &span, &size);
        if (status)
            return status == AETHER_BUSY ? AETHER_OK : status;
        if (tty.output.end - tty.output.begin >= lane->capacity)
            return AETHER_BUSY;
        if (size > remaining)
            size = remaining;
        status = tty_emit(span, size);
        if (status)
            return status;
        (void)device_advance(lane, size);
        remaining -= size;
    }
    return AETHER_OK;
}

static void deliver(struct device_peer *peer);

static int control(struct device_peer *peer, struct device_rpc *rpc,
                   const struct device_cap *offer, struct device_cap *out) {
    (void)out;
    if (offer->handle)
        return AETHER_INVALID;
    if (rpc->method == TTY_SET_OWNER) {
        if (peer->identity.uid || rpc->arg[0] >= AETHER_ID_UNCHANGED)
            return AETHER_DENIED;
        uint32_t next = (uint32_t)rpc->arg[0];
        rpc->arg[0] = tty.owner;
        tty.owner = next;
        release();
        tty.watcher = NULL;
        buffer_free(&tty.edit);
        buffer_free(&tty.input);
        return AETHER_OK;
    }
    if (peer->identity.uid && peer->identity.uid != tty.owner)
        return AETHER_DENIED;
    switch (rpc->method) {
    case TTY_DESCRIBE:
        rpc->arg[0] = tty.mode;
        rpc->arg[1] = tty.columns;
        rpc->arg[2] = tty.rows;
        return AETHER_OK;
    case TTY_CONFIGURE:
        if (!(peer->features & TTY_SETTINGS))
            return AETHER_DENIED;
        if (rpc->arg[0] & ~(uint64_t)TTY_DEFAULT)
            return AETHER_INVALID;
        if (tty.hidden)
            return AETHER_BUSY;
        if (rpc->arg[1]) {
            buffer_free(&tty.edit);
            buffer_free(&tty.input);
        }
        tty.mode = (uint32_t)rpc->arg[0];
        return AETHER_OK;
    case TTY_FOCUS:
        if (!device_lane_find(peer->lanes, TTY_INPUT))
            return AETHER_DENIED;
        if (tty.focus && tty.focus != peer->tag)
            return AETHER_BUSY;
        if (rpc->arg[0] > TTY_FOCUS_HIDDEN)
            return AETHER_INVALID;
        if (rpc->arg[0] == TTY_FOCUS_HIDDEN && !tty.hidden) {
            buffer_free(&tty.edit);
            buffer_free(&tty.input);
            tty.saved_mode = tty.mode;
            tty.mode = TTY_DEFAULT & ~TTY_ECHO;
            tty.hidden = true;
        }
        tty.focus = peer->tag;
        rpc->arg[0] = tty.mode;
        deliver(peer);
        return AETHER_OK;
    case TTY_RELEASE:
        if (tty.focus == peer->tag)
            release();
        return AETHER_OK;
    case TTY_WATCH:
        if (!device_lane_find(peer->lanes, TTY_EVENTS))
            return AETHER_DENIED;
        if (rpc->arg[0]) {
            if (tty.watcher && tty.watcher != peer)
                return AETHER_BUSY;
            tty.watcher = peer;
        } else if (tty.watcher == peer) {
            tty.watcher = NULL;
        }
        return AETHER_OK;
    case TTY_FLUSH:
        return flush(peer);
    default:
        return AETHER_NOT_SUPPORTED;
    }
}

static void deliver(struct device_peer *peer) {
    struct device_lane *lane = device_lane_find(peer->lanes, TTY_INPUT);
    if (!lane) {
        release();
        return;
    }
    struct buffer *in = &tty.input;
    void *span;
    size_t space;
    while (in->begin < in->end && !device_span(lane, &span, &space)) {
        size_t amount = 0;
        bool done = false;
        while (amount < space && amount < in->end - in->begin) {
            uint8_t byte = in->data[in->begin + amount++];
            if ((tty.mode & TTY_CANONICAL) &&
                (byte == '\n' || byte == 4 ||
                 (byte == 3 && (tty.mode & TTY_SIGNALS)))) {
                done = true;
                break;
            }
        }
        memcpy(span, in->data + in->begin, amount);
        (void)device_advance(lane, amount);
        if (tty.hidden)
            memset(in->data + in->begin, 0, amount);
        buffer_consume(in, amount);
        if (done || !(tty.mode & TTY_CANONICAL)) {
            release();
            break;
        }
    }
}

int aether_main(const struct aether_bootstrap *boot) {
    static const struct device_ops ops = {.protocol = TTY_PROTOCOL,
                                          .features = TTY_INPUT | TTY_OUTPUT |
                                                      TTY_SETTINGS | TTY_EVENTS,
                                          .disconnect = disconnect,
                                          .attach = attach,
                                          .control = control};
    int status = tty_discover();
    if (status)
        return status;
    struct device_server server;
    status = device_server_open(&server, boot->endpoint, "tty/0", &ops);
    while (!status) {
        status = device_server_poll(&server);
        if (!status)
            status = tty_pump();
        if (status)
            break;
        for (struct device_peer *peer = server.peers; peer; peer = peer->next)
            if (peer->tag == tty.focus)
                deliver(peer);
        status = device_server_wait(
            &server,
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000));
    }
    return status;
}
