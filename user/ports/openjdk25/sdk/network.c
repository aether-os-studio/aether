// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "network.h"
#include "net.h"

#include <aether/boot.h>
#include <aether/lock.h>
#include <aether/ring.h>
#include <stdlib.h>
#include <string.h>

static struct native_net network;
static struct ulock network_lock = ULOCK_INITIALIZER;
static _Atomic uint32_t changed;
static bool connected;

void aether_network_notify(void) { aether_ring_notify(&changed); }

uint32_t aether_network_arm(struct aether_futex_wait *word) {
    word->address = (uintptr_t)&changed;
    word->expected = aether_ring_arm(&changed);
    return word->expected;
}

static void note_event(const struct aether_net_control *control) {
    (void)control;
    aether_network_notify();
}

static void close_network(void) {
    ulock_lock(&network_lock);
    if (connected) {
        connected = false;
        native_net_close(&network);
        memset(&network, 0, sizeof(network));
        aether_network_notify();
    }
    ulock_unlock(&network_lock);
}

static int open_network(void) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot)
        return AETHER_BAD_HANDLE;
    network.event = note_event;
    network.complete = note_event;
    int status =
        native_net_open(&network, boot->endpoint, AETHER_NET_TRANSFER_MAX);
    if (!status && atexit(close_network) != 0)
        status = AETHER_NO_MEMORY;
    if (status) {
        native_net_close(&network);
        memset(&network, 0, sizeof(network));
    } else {
        connected = true;
    }
    return status;
}

int aether_network_request(struct aether_net_control *request, void *data,
                           size_t capacity, bool output) {
    if (capacity > AETHER_NET_TRANSFER_MAX)
        return AETHER_LIMIT;
    ulock_lock(&network_lock);
    int status = connected ? AETHER_OK : open_network();
    if (!status) {
        aether_handle_t memory = capacity ? network.memory : 0;
        if (capacity && !output)
            memcpy(network.bytes, data, capacity);
        request->status = 0;
        status = native_net_call(&network, request, memory, 0, capacity);
        if (!status && output && capacity) {
            if (request->length > capacity)
                status = AETHER_INVALID;
            else
                memcpy(data, network.bytes, request->length);
        }
    }
    ulock_unlock(&network_lock);
    return status;
}

int aether_network_wait(const struct aether_futex_wait *words, size_t count,
                        uint64_t deadline) {
    ulock_lock(&network_lock);
    if (!connected) {
        ulock_unlock(&network_lock);
        return AETHER_CLOSED;
    }
    int status = native_net_events(&network, 0);
    struct aether_queue_wait queue = {
        .queue = network.reply.queue,
        .sequence = aether_queue_sequence(network.reply.mapping),
    };
    bool pending = aether_queue_pending(network.reply.mapping);
    ulock_unlock(&network_lock);
    if (status || pending)
        return status;
    return aether_wait_sources(&queue, 1, words, count, deadline);
}
