#include <aether/input-server.h>
#include <aether/boot.h>
#include <aether/config.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

_Static_assert(sizeof(struct aether_input_sample) == 32, "input record ABI");
struct device_server input_server;
static struct aether_input_device **devices;
static size_t count;
static uint32_t owner;

static bool input_allowed(const struct device_peer *peer) {
    return !peer->identity.uid || peer->identity.uid == owner;
}

int input_add(const struct aether_input_device *description) {
    size_t i = 0;
    while (i < count && devices[i])
        ++i;
    if (i == count) {
        if (i >= INT32_MAX || i >= SIZE_MAX / sizeof(*devices))
            return AETHER_LIMIT;
        void *table = urealloc(devices, (i + 1) * sizeof(*devices));
        if (!table)
            return AETHER_NO_MEMORY;
        devices = table;
        devices[count++] = NULL;
    }
    devices[i] = umalloc(sizeof(*description));
    if (!devices[i])
        return AETHER_NO_MEMORY;
    *devices[i] = *description;
    return (int)i;
}

void input_remove(int index) {
    if (index < 0 || (size_t)index >= count)
        return;
    ufree(devices[index]);
    devices[index] = NULL;
    while (count && !devices[count - 1])
        --count;
    if (!count) {
        ufree(devices);
        devices = NULL;
    }
}

struct listener {
    bool lost;
};

void input_emit(int index, uint16_t type, uint16_t code, int32_t value) {
    if (index < 0 || (size_t)index >= count || !devices[index])
        return;
    struct aether_input_device *device = devices[index];
    if (type == AETHER_INPUT_EV_KEY && code < AETHER_INPUT_KEY_BITS) {
        uint32_t mask = UINT32_C(1) << (code % 32);
        if (value)
            device->pressed[code / 32] |= mask;
        else
            device->pressed[code / 32] &= ~mask;
    } else if (type == AETHER_INPUT_EV_ABS && code < AETHER_INPUT_ABS_BITS) {
        device->abs[code].value = value;
    }
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    for (struct device_peer *p = input_server.peers; p; p = p->next) {
        struct listener *state = p->context;
        struct device_lane *lane = p->lanes;
        if (!lane)
            continue;
        void *data;
        size_t size;
        if (device_span(lane, &data, &size) ||
            size < sizeof(struct aether_input_sample)) {
            state->lost = true;
            continue;
        }
        struct aether_input_sample *sample = data;
        *sample = (struct aether_input_sample){
            .event = {.seconds = now / INT64_C(1000000000),
                      .microseconds = now % INT64_C(1000000000) / 1000,
                      .type = type,
                      .code = code,
                      .value = value},
            .device = (uint32_t)index,
            .flags = state->lost ? AETHER_INPUT_LOST : 0};
        state->lost = false;
        (void)device_advance(lane, sizeof(*sample));
    }
}

static int connect(struct device_peer *peer) {
    peer->context = ucalloc(1, sizeof(struct listener));
    return peer->context ? AETHER_OK : AETHER_NO_MEMORY;
}

static void disconnect(struct device_peer *peer) { ufree(peer->context); }

static int subscribe(struct device_peer *peer, uint32_t key,
                     enum device_direction direction, size_t capacity) {
    (void)capacity;
    return input_allowed(peer) && (peer->features & AETHER_INPUT_EVENTS) &&
                   !key && direction == DEVICE_FROM_DRIVER
               ? AETHER_OK
               : AETHER_DENIED;
}

static int describe(struct device_peer *peer, struct device_rpc *rpc,
                    const struct device_cap *offer, struct device_cap *out) {
    if (!input_allowed(peer))
        return AETHER_DENIED;
    if (offer->handle)
        return AETHER_INVALID;
    if (rpc->method == AETHER_INPUT_COUNT) {
        rpc->arg[0] = count;
        return AETHER_OK;
    }
    if (rpc->method != AETHER_INPUT_DESCRIBE)
        return AETHER_NOT_SUPPORTED;
    uint64_t index = rpc->arg[0];
    if (index >= count || !devices[index])
        return AETHER_NOT_FOUND;
    size_t bytes = sizeof(**devices);
    int64_t memory = aether_memory_create((bytes + AETHER_PAGE_SIZE - 1) &
                                              ~(size_t)(AETHER_PAGE_SIZE - 1),
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    *out = (struct device_cap){.handle = (aether_handle_t)memory,
                               .length = bytes,
                               .rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP};
    return aether_memory_write(out->handle, 0, devices[index], bytes);
}

int input_start(const struct aether_bootstrap *boot, const char *name) {
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    const char prefix[] = "owner=";
    for (size_t i = 1; i < boot->argument_count; ++i) {
        size_t length = sizeof(prefix) - 1;
        if (strnlen(argv[i], length) < length ||
            memcmp(argv[i], prefix, length))
            continue;
        uint64_t uid;
        if (!udecimal(argv[i] + length, &uid) || uid >= AETHER_ID_UNCHANGED)
            return AETHER_INVALID;
        owner = (uint32_t)uid;
    }
    static const struct device_ops ops = {.protocol = AETHER_INPUT_VERSION,
                                          .features = AETHER_INPUT_EVENTS,
                                          .connect = connect,
                                          .disconnect = disconnect,
                                          .attach = subscribe,
                                          .control = describe};
    return device_server_open(&input_server, boot->endpoint, name, &ops);
}
