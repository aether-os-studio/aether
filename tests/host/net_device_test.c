#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <aether/string.h>
#include <net/netserver/device.h>
#include <net/virtio-net/device.h>
#include <aether/syscall.h>

struct fake_backend {
    struct net_device *owner;
    unsigned int retained;
    bool release_during_stop, stopping;
};
static unsigned int freed, stops;
static unsigned int open_calls, busy_opens, yields;
static int open_error;
static int64_t now;
int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    return now;
}
int aether_yield(void) {
    ++yields;
    now += INT64_C(100000000);
    return AETHER_OK;
}
static void release_rx(void *context, uint16_t slot) {
    struct fake_backend *state = context;
    assert(slot < 2 && state->retained != 0);
    --state->retained;
}
static void get_info(void *context, struct net_device_info *info) {
    struct fake_backend *state = context;
    *info = (struct net_device_info){.rx_retained = (uint16_t)state->retained};
}
static void stop(void *context) {
    struct fake_backend *state = context;
    ++stops;
    state->stopping = true;
    if (state->release_during_stop)
        net_device_release_rx(state->owner, 0);
    assert(state->stopping); /* release must not free the still-running stop */
    state->stopping = false;
}
static void destroy(void *context) {
    struct fake_backend *state = context;
    assert(!state->stopping && state->retained == 0);
    ++freed;
    free(state);
}
static int starting = AETHER_BUSY;
static int ready(void *context) {
    (void)context;
    return starting;
}
static const struct net_device_ops background = {.release_rx = release_rx,
                                                 .get_info = get_info,
                                                 .ready = ready,
                                                 .stop = stop,
                                                 .destroy = destroy};
static const struct net_device_ops operations = {.release_rx = release_rx,
                                                 .get_info = get_info,
                                                 .stop = stop,
                                                 .destroy = destroy};
int virtio_net_device_open(struct net_device *device, aether_handle_t authority,
                           const struct aether_device_info *info) {
    (void)authority;
    if (info->kind != AETHER_DEVICE_PCI_BAR)
        return AETHER_NOT_FOUND;
    ++open_calls;
    if (busy_opens != 0) {
        --busy_opens;
        return AETHER_BUSY;
    }
    if (open_error != AETHER_OK)
        return open_error;
    struct fake_backend *state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->owner = device;
    device->ops = &operations;
    device->context = state;
    return AETHER_OK;
}
int main(void) {
    struct net_device device;
    struct aether_device_info info = {0};
    assert(net_device_open(&device, 1, &info) == AETHER_NOT_FOUND);
    net_device_stop(&device);
    assert(freed == 0);
    info.kind = AETHER_DEVICE_PCI_BAR;
    assert(net_device_open(&device, 1, &info) == AETHER_OK);
    struct fake_backend *state = device.context;
    state->retained = 2;
    net_device_stop(&device);
    assert(device.failed && stops == 1 && freed == 0);
    net_device_release_rx(&device, 0);
    assert(freed == 0);
    net_device_release_rx(&device, 1);
    assert(freed == 1 && device.context == NULL && device.ops == NULL);
    net_device_stop(&device);
    assert(stops == 1);

    assert(net_device_open(&device, 1, &info) == AETHER_OK);
    state = device.context;
    state->retained = 1;
    state->release_during_stop = true;
    net_device_stop(&device);
    assert(freed == 2 && stops == 2 && device.context == NULL);
    struct net_device_info status;
    net_device_get_info(&device, &status);
    assert(status.rx_retained == 0);
    assert(net_device_poll(&device) == AETHER_CLOSED);
    /* A probe racing with domain reset must recover without replacing an
     * already opened interface or leaking a failed attempt. */
    struct net_device first, second;
    assert(net_device_open(&first, 1, &info) == AETHER_OK);
    void *first_context = first.context;
    unsigned int attempts = open_calls;
    busy_opens = 3;
    assert(net_device_open(&second, 1, &info) == AETHER_OK);
    assert(open_calls == attempts + 4 && yields == 3);
    assert(first.context == first_context && second.context != first_context);
    net_device_stop(&first);
    net_device_stop(&second);
    assert(freed == 4);

    attempts = open_calls;
    unsigned int previous_yields = yields;
    open_error = AETHER_BUSY;
    assert(net_device_open(&device, 1, &info) == AETHER_TIMED_OUT);
    assert(yields == previous_yields + 10 && open_calls == attempts + 10);
    assert(device.context == NULL && device.ops == NULL && freed == 4);
    attempts = open_calls;
    previous_yields = yields;
    open_error = AETHER_CLOSED;
    assert(net_device_open(&device, 1, &info) == AETHER_CLOSED);
    assert(open_calls == attempts + 1 && yields == previous_yields);
    open_error = AETHER_TIMED_OUT;
    assert(net_device_open(&device, 1, &info) == AETHER_TIMED_OUT);
    assert(open_calls == attempts + 2 && yields == previous_yields);
    /* A device without a ready hook is ready once open; one started in the
     * background reports its own progress until it is stopped. */
    open_error = AETHER_OK;
    assert(net_device_open(&device, 1, &info) == AETHER_OK);
    assert(net_device_ready(&device) == AETHER_OK);
    device.ops = &background;
    assert(net_device_ready(&device) == AETHER_BUSY);
    starting = AETHER_OK;
    assert(net_device_ready(&device) == AETHER_OK);
    net_device_stop(&device);
    assert(net_device_ready(&device) == AETHER_CLOSED);
    assert(net_device_ready(NULL) == AETHER_CLOSED);
    puts("net device: background start readiness passed");
    puts("net device: transient startup contention and bounded failure passed");
    puts("net device: retained RX and reentrant shutdown lifetime passed");
    return 0;
}
