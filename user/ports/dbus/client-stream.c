#include "dbus-aether.h"
#include "transport.h"
#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct dbus_aether_stream {
    struct ulock lock;
    struct bus_stream bus;
    bool closed;
};

int dbus_aether_stream_open(const char *name, struct dbus_aether_stream **out) {
    if (!out)
        return AETHER_INVALID;
    *out = NULL;
    struct dbus_aether_stream *stream = ucalloc(1, sizeof(*stream));
    if (!stream)
        return AETHER_NO_MEMORY;
    ulock_init(&stream->lock);
    int status = bus_stream_connect(&stream->bus, name);
    if (status) {
        dbus_aether_stream_free(stream);
        return status;
    }
    *out = stream;
    return AETHER_OK;
}

void dbus_aether_stream_close(struct dbus_aether_stream *stream) {
    ulock_lock(&stream->lock);
    if (!stream->closed) {
        stream->closed = true;
        if (stream->bus.port.channel)
            (void)aether_channel_close(stream->bus.port.channel);
    }
    ulock_unlock(&stream->lock);
}

void dbus_aether_stream_free(struct dbus_aether_stream *stream) {
    if (!stream)
        return;
    bus_stream_close(&stream->bus);
    ufree(stream);
}

int64_t dbus_aether_stream_read(struct dbus_aether_stream *stream, void *data,
                                size_t size) {
    ulock_lock(&stream->lock);
    int64_t status = stream->closed ? AETHER_CLOSED
                                    : bus_stream_read(&stream->bus, data, size);
    ulock_unlock(&stream->lock);
    return status;
}

int64_t dbus_aether_stream_write(struct dbus_aether_stream *stream,
                                 const void *data, size_t size) {
    ulock_lock(&stream->lock);
    int64_t status = stream->closed
                         ? AETHER_CLOSED
                         : bus_stream_write(&stream->bus, data, size, NULL, 0);
    ulock_unlock(&stream->lock);
    return status;
}

int dbus_aether_stream_wait(struct dbus_aether_stream *stream, bool writing,
                            const struct aether_futex_wait *interrupt,
                            uint64_t deadline) {
    for (;;) {
        ulock_lock(&stream->lock);
        if (stream->closed) {
            ulock_unlock(&stream->lock);
            return AETHER_CLOSED;
        }
        struct bus_stream *bus = &stream->bus;
        const struct aether_queue_wait queue = {
            .queue = bus->port.queue,
            .sequence = aether_queue_sequence(bus->port.mapping),
        };
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        int status = AETHER_BUSY;
        if (writing) {
            if (bus_stream_closed(bus))
                status = AETHER_CLOSED;
            else if (now >= bus->retry_at)
                status = AETHER_OK;
        } else if (bus_stream_readable(bus)) {
            status = AETHER_OK;
        }
        /* A peer can exit without sending EOF or changing this queue. */
        uint64_t wake = writing ? bus->retry_at : now + UINT64_C(100000000);
        ulock_unlock(&stream->lock);
        if (status != AETHER_BUSY)
            return status;
        if (now >= deadline)
            return AETHER_TIMED_OUT;
        if (wake > deadline)
            wake = deadline;
        status =
            aether_wait_sources(&queue, 1, interrupt, interrupt != NULL, wake);
        if (interrupt) {
            const _Atomic uint32_t *word =
                (const void *)(uintptr_t)interrupt->address;
            if (atomic_load_explicit(word, memory_order_acquire) !=
                interrupt->expected)
                return AETHER_INTERRUPTED;
        }
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT)
            return status;
    }
}
