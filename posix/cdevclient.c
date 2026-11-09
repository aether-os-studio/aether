#include "cdevclient.h"

#include "nodes.h"

#include <aether/ambus.h>
#include <aether/cdev.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#define CDEV_REPLY_QUEUE 8U
#define CDEV_ANSWERS_PER_PASS 8U
/* How long one question may go unanswered before the scan starts over. */
#define CDEV_ANSWER_NS UINT64_C(2000000000)
#define CDEV_ENUMERATE_COOKIE UINT64_C(1)
#define CDEV_NODES_COOKIE UINT64_C(2)

enum cdev_phase { CDEV_IDLE, CDEV_ENUMERATING, CDEV_LISTING };

struct provider {
    char name[AMBUS_NAME_SIZE];
    struct aether_cdev_node *nodes;
    size_t count;
    bool seen;
};

static aether_handle_t bus, queue, reply;
static uint32_t page_size;
static const struct aether_queue_header *mapping;
static bool watching, rescan = true;
static enum cdev_phase phase;
static uint64_t deadline;
static char cursor[AMBUS_NAME_SIZE];
static struct provider *providers;
static size_t provider_count;

static bool open_ends(void) {
    if (mapping != NULL)
        return true;
    int64_t created = aether_queue_create(CDEV_REPLY_QUEUE);
    if (created < 0)
        return false;
    queue = (aether_handle_t)created;
    int64_t mapped = aether_queue_map(queue, 0, 0);
    if (mapped < 0)
        return false;
    created = aether_channel_create(queue);
    if (created < 0)
        return false;
    mapping = (const struct aether_queue_header *)(uintptr_t)mapped;
    reply = (aether_handle_t)created;
    return true;
}

static uint64_t now(void) {
    int64_t clock = aether_clock(AETHER_CLOCK_MONOTONIC);
    return clock < 0 ? 0 : (uint64_t)clock;
}

static struct provider *provider_named(const char *name) {
    for (size_t index = 0; index < provider_count; ++index)
        if (memcmp(providers[index].name, name,
                   sizeof(providers[index].name)) == 0)
            return &providers[index];
    return NULL;
}

static void publish_node(const struct aether_cdev_node *node) {
    struct posix_device device = {.mode = 0020000U | (node->mode & 07777U),
                                  .device =
                                      AETHER_DEVICE(node->major, node->minor),
                                  .subsystem = "cdev"};
    size_t length = strnlen(node->name, sizeof(node->name));
    if (length == 0 || length >= sizeof(device.name))
        return;
    memcpy(device.name, node->name, length);
    device.name[length] = 0;
    (void)posix_nodes_devtmpfs_publish(&device);
}

static void unpublish_node(const struct aether_cdev_node *node) {
    char name[AETHER_CDEV_NAME_MAX + 1];
    size_t length = strnlen(node->name, sizeof(node->name));
    memcpy(name, node->name, length);
    name[length] = 0;
    posix_nodes_devtmpfs_unpublish(name);
}

static void provider_clear(struct provider *provider) {
    for (size_t index = 0; index < provider->count; ++index)
        if (provider->nodes[index].kind == AETHER_CDEV_KIND_CHAR)
            unpublish_node(&provider->nodes[index]);
    ufree(provider->nodes);
    provider->nodes = NULL;
    provider->count = 0;
}

static bool node_listed(const struct aether_cdev_node *nodes, size_t count,
                        const struct aether_cdev_node *node) {
    for (size_t index = 0; index < count; ++index)
        if (memcmp(&nodes[index], node, sizeof(*node)) == 0)
            return true;
    return false;
}

/* A fresh list replaces the old one. Nodes on both stay published: dropping
 * and re-adding them would tell udev, and whoever has them open, they left. */
static void provider_update(const char *name, struct aether_cdev_node *nodes,
                            size_t count) {
    struct provider *provider = provider_named(name);
    if (provider == NULL) {
        struct provider *grown =
            urealloc(providers, (provider_count + 1) * sizeof(*providers));
        if (grown == NULL) {
            ufree(nodes);
            return;
        }
        providers = grown;
        provider = &providers[provider_count++];
        *provider = (struct provider){0};
        memcpy(provider->name, name, sizeof(provider->name));
    }
    for (size_t index = 0; index < provider->count; ++index)
        if (provider->nodes[index].kind == AETHER_CDEV_KIND_CHAR &&
            !node_listed(nodes, count, &provider->nodes[index]))
            unpublish_node(&provider->nodes[index]);
    for (size_t index = 0; index < count; ++index)
        if (nodes[index].kind == AETHER_CDEV_KIND_CHAR &&
            !node_listed(provider->nodes, provider->count, &nodes[index]))
            publish_node(&nodes[index]);
    ufree(provider->nodes);
    provider->nodes = nodes;
    provider->count = count;
    provider->seen = true;
}

static void scan_finished(void) {
    for (size_t index = 0; index < provider_count;) {
        if (providers[index].seen) {
            providers[index].seen = false;
            ++index;
            continue;
        }
        provider_clear(&providers[index]);
        providers[index] = providers[--provider_count];
    }
    phase = CDEV_IDLE;
}

static void enumerate_next(void) {
    if (ambus_enumerate(bus, reply, AETHER_CDEV_PREFIX,
                        cursor[0] != 0 ? cursor : NULL,
                        CDEV_ENUMERATE_COOKIE) != AETHER_OK) {
        phase = CDEV_IDLE;
        rescan = true;
        return;
    }
    phase = CDEV_ENUMERATING;
    deadline = now() + CDEV_ANSWER_NS;
}

int posix_cdevclient_start(aether_handle_t bus_handle, uint32_t page) {
    bus = bus_handle;
    page_size = page;
    if (bus == 0 || !open_ends())
        return AETHER_OK;
    if (!watching &&
        ambus_watch(bus, reply, AETHER_CDEV_PREFIX, 0) == AETHER_OK)
        watching = true;
    if (phase != CDEV_IDLE && now() >= deadline) {
        /* A provider that never answered is dropped by the next pass. */
        phase = CDEV_IDLE;
        rescan = true;
    }
    if (phase != CDEV_IDLE || !rescan)
        return AETHER_OK;
    rescan = false;
    cursor[0] = 0;
    enumerate_next();
    return AETHER_OK;
}

bool posix_cdevclient_owns(uint64_t device) {
    for (size_t index = 0; index < provider_count; ++index)
        for (size_t node = 0; node < providers[index].count; ++node) {
            const struct aether_cdev_node *entry =
                &providers[index].nodes[node];
            if (entry->kind == AETHER_CDEV_KIND_CHAR &&
                AETHER_DEVICE(entry->major, entry->minor) == device)
                return true;
        }
    return false;
}

bool posix_cdevclient_watching(void) { return mapping != NULL; }

void posix_cdevclient_observe(struct aether_queue_wait *wait) {
    *wait =
        mapping != NULL
            ? (struct aether_queue_wait){queue, aether_queue_sequence(mapping)}
            : (struct aether_queue_wait){0, 0};
}

/* The bus named the next provider: ask it for its nodes. */
static void enumerated(const struct ambus_control *control,
                       aether_handle_t capability) {
    if (control->status != AETHER_OK) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        scan_finished();
        return;
    }
    memcpy(cursor, control->name, sizeof(cursor));
    cursor[sizeof(cursor) - 1U] = 0;
    int sent = capability != 0
                   ? aether_cdev_send(capability, AETHER_CDEV_NODES, AETHER_OK,
                                      reply, 0, CDEV_NODES_COOKIE, NULL)
                   : AETHER_INVALID;
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (sent != AETHER_OK) {
        enumerate_next();
        return;
    }
    phase = CDEV_LISTING;
    deadline = now() + CDEV_ANSWER_NS;
}

static void listed(const struct aether_completion *completion,
                   const struct aether_cdev_control *control,
                   aether_handle_t capability) {
    uint64_t count = control->arguments[0];
    size_t bytes = (size_t)count * sizeof(struct aether_cdev_node);
    struct aether_cdev_node *nodes = NULL;
    bool valid = control->status == AETHER_OK &&
                 count <= completion->length / sizeof(*nodes);
    if (valid && count != 0) {
        nodes = umalloc(bytes);
        /* The list is shorter than a page, but only whole pages map. */
        size_t mapped = (bytes + page_size - 1U) & ~((size_t)page_size - 1U);
        int64_t window =
            nodes != NULL && capability != 0
                ? aether_map_any(0, capability, 0, mapped, AETHER_PROT_READ)
                : AETHER_INVALID;
        if (window >= 0) {
            memcpy(nodes, (const void *)(uintptr_t)window, bytes);
            (void)aether_unmap(0, (uint64_t)window, mapped);
        } else {
            valid = false;
        }
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (valid)
        provider_update(cursor, nodes, (size_t)count);
    else
        ufree(nodes);
    enumerate_next();
}

bool posix_cdevclient_poll(void) {
    if (mapping == NULL)
        return false;
    bool work = false;
    for (size_t pass = 0; pass < CDEV_ANSWERS_PER_PASS; ++pass) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        if (aether_queue_receive(queue, mapping, &completion, &capability) !=
            AETHER_OK)
            break;
        work = true;
        struct ambus_control bus_control;
        struct aether_cdev_control cdev_control;
        if (ambus_decode(&completion, &bus_control) == AETHER_OK) {
            if (bus_control.operation == AMBUS_NOTICE)
                rescan = true;
            if (bus_control.operation == AMBUS_ENUMERATE &&
                phase == CDEV_ENUMERATING &&
                completion.cookie == CDEV_ENUMERATE_COOKIE) {
                enumerated(&bus_control, capability);
                continue;
            }
        } else if (aether_cdev_decode(&completion, &cdev_control) ==
                       AETHER_OK &&
                   cdev_control.operation == AETHER_CDEV_NODES &&
                   phase == CDEV_LISTING &&
                   completion.cookie == CDEV_NODES_COOKIE) {
            listed(&completion, &cdev_control, capability);
            continue;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    /* start() is also what gives up on a provider that never answered. */
    if ((phase == CDEV_IDLE && rescan) ||
        (phase != CDEV_IDLE && now() >= deadline))
        (void)posix_cdevclient_start(bus, page_size);
    return work;
}
