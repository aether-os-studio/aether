#include "tty.h"
#include <aether/ddi.h>
#include <aether/config.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct backend {
    struct backend *next;
    char name[AMBUS_NAME_SIZE];
    struct device_session session;
    struct device_lane *source, *sink;
    struct keyboard keys;
    size_t delivered;
    bool keyboard;
};

static struct ddi_discovery discovery;
static struct backend *backends;

static void drop(struct backend *b) {
    device_disconnect(&b->session);
    ufree(b);
}

static int join(void *context, const char *name, aether_handle_t endpoint) {
    (void)context;
    for (struct backend *b = backends; b; b = b->next)
        if (uequal(b->name, name))
            return AETHER_BUSY;
    struct backend *b = ucalloc(1, sizeof(*b));
    if (!b)
        return AETHER_NO_MEMORY;
    memcpy(b->name, name, sizeof(b->name));
    b->keyboard = umatches("input/*", name);
    int status;
    if (b->keyboard) {
        status = device_connect_at(&b->session, endpoint, AETHER_INPUT_VERSION,
                                   AETHER_INPUT_EVENTS, 0);
        if (!status)
            status = device_attach(&b->session, 0, DEVICE_FROM_DRIVER,
                                   AETHER_PAGE_SIZE, &b->source);
    } else {
        status = device_connect_at(&b->session, endpoint, CONSOLE_PROTOCOL,
                                   TTY_OUTPUT, TTY_INPUT);
        if (!status)
            status = device_attach(&b->session, TTY_OUTPUT, DEVICE_TO_DRIVER,
                                   AETHER_PAGE_SIZE * 4, &b->sink);
        if (!status && (b->session.features & TTY_INPUT))
            status = device_attach(&b->session, TTY_INPUT, DEVICE_FROM_DRIVER,
                                   AETHER_PAGE_SIZE, &b->source);
        if (!status) {
            struct device_rpc size = {.method = CONSOLE_GEOMETRY};
            if (!device_control(&b->session, &size) && size.arg[0] &&
                size.arg[1]) {
                tty.columns = (uint32_t)size.arg[0];
                tty.rows = (uint32_t)size.arg[1];
            }
        }
    }
    if (status) {
        drop(b);
        return status;
    }
    b->next = backends;
    backends = b;
    return AETHER_OK;
}

int tty_discover(void) { return ddi_subscribe(&discovery); }

static int collect(struct backend *b) {
    void *data;
    size_t bytes;
    int status = device_span(b->source, &data, &bytes);
    if (status)
        return status == AETHER_BUSY ? AETHER_OK : status;
    if (b->keyboard) {
        const struct aether_input_sample *samples = data;
        if (bytes % sizeof(*samples))
            return AETHER_INVALID;
        for (size_t i = 0; i < bytes / sizeof(*samples); ++i) {
            status = tty_key(&b->keys, &samples[i]);
            if (status)
                return status;
        }
    } else {
        for (size_t i = 0; i < bytes; ++i) {
            status = tty_byte(((const uint8_t *)data)[i]);
            if (status)
                return status;
        }
    }
    return device_advance(b->source, bytes);
}

int tty_pump(void) {
    int result = ddi_discover(&discovery, join, NULL);
    if (result)
        return result;
    for (struct backend **at = &backends; *at;) {
        struct backend *b = *at;
        if (aether_channel_status(b->session.channel) != AETHER_OK) {
            *at = b->next;
            drop(b);
            continue;
        }
        if (b->source) {
            int status = collect(b);
            if (status)
                return status;
        }
        at = &b->next;
    }
    /* Each sink can progress independently, including across a ring wrap.
     * Retire a prefix only when every attached sink has consumed it. */
    struct buffer *out = &tty.output;
    size_t bytes = out->end - out->begin;
    size_t common = bytes;
    bool attached = false;
    for (struct backend *b = backends; b && bytes; b = b->next) {
        if (!b->sink)
            continue;
        attached = true;
        void *data;
        size_t space;
        while (b->delivered < bytes && !device_span(b->sink, &data, &space)) {
            size_t amount = bytes - b->delivered;
            if (amount > space)
                amount = space;
            memcpy(data, out->data + out->begin + b->delivered, amount);
            (void)device_advance(b->sink, amount);
            b->delivered += amount;
        }
        if (common > b->delivered)
            common = b->delivered;
    }
    if (attached && common) {
        for (struct backend *b = backends; b; b = b->next)
            if (b->sink)
                b->delivered -= common;
        buffer_consume(out, common);
    }
    return AETHER_OK;
}
