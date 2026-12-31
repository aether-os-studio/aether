/* Two identical PCI functions, each providing one virtual child device.
 * The third role is an application with just a read-only registry endpoint. */
#include <aether/boot.h>
#include <aether/config.h>
#include <aether/ddi.h>
#include <aether/device-server.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>

enum { IDENTIFY = DEVICE_FIRST_METHOD, UNPLUG };
#define TEST_PROTOCOL UINT32_C(0x544f0001)
static uint64_t resource, parent_id;
static bool quit;

static int failure(int line) {
    char log[80];
    usnprintf(log, sizeof(log), "topology: check at line %d failed", line);
    (void)aether_log_print(AETHER_LOG_ERROR, log, strlen(log));
    return AETHER_FAULT;
}

#define CHECK(e)                                                               \
    do {                                                                       \
        if (!(e))                                                              \
            return failure(__LINE__);                                          \
    } while (0)

static int rpc(struct device_peer *peer, struct device_rpc *request,
               const struct device_cap *offer, struct device_cap *result) {
    (void)peer;
    (void)offer;
    (void)result;
    if (request->method == UNPLUG && !parent_id)
        quit = true;
    else if (request->method == IDENTIFY) {
        request->arg[0] = resource;
        request->arg[1] = parent_id;
    } else
        return AETHER_NOT_SUPPORTED;
    return AETHER_OK;
}

static int pci(const struct aether_bootstrap *boot, const char *slot) {
    size_t bars = 0, bridges = 0;
    for (uint64_t i = 0;; ++i) {
        struct aether_device_info info;
        int status = ddi_resource_at(i, &info);
        if (status == AETHER_NOT_FOUND)
            break;
        CHECK(!status);
        if (info.kind == AETHER_DEVICE_PCI_BRIDGE) {
            ++bridges;
            CHECK(ddi_open(boot->ddi, info.index) == AETHER_DENIED);
            continue;
        }
        char found[sizeof("ffff:ff:ff.f")];
        usnprintf(found, sizeof(found), "%04x:%02x:%02x.%x", info.pci_segment,
                  info.pci_bus, info.pci_slot, info.pci_function);
        CHECK(uequal(slot, found));
        if (info.kind != AETHER_DEVICE_PCI_BAR || info.pci_bar != 0)
            continue;
        ++bars;
        resource = info.index;
        CHECK(ddi_config(boot->ddi, info.index, 0, 2) == 0x1b36);
        struct ddi_mapping mapping;
        status = ddi_map_bar(boot->ddi, &info, 0, AETHER_PROT_READ, &mapping);
        if (status) {
            char text[128];
            usnprintf(text, sizeof(text),
                      "topology: %s bar %u resource %u at %llx, map failed %d",
                      slot, info.index, info.resource,
                      (unsigned long long)info.address, status);
            (void)aether_log_print(AETHER_LOG_ERROR, text, strlen(text));
            return status;
        }
        CHECK(mapping.registers && mapping.size == info.size);
        ddi_unmap_region(&mapping);
        CHECK(!mapping.address && !mapping.device);
    }
    CHECK(bars == 1 && bridges != 0);
    return AETHER_OK;
}

static int probe(void *opaque, const char *name, aether_handle_t endpoint) {
    const char *expected = opaque;
    if (parent_id || !uequal(name, expected))
        return AETHER_INVALID;
    struct device_session parent;
    int status = device_connect_at(&parent, endpoint, TEST_PROTOCOL, 0, 0);
    if (status)
        return status;
    struct device_rpc request = {.method = IDENTIFY};
    status = device_control(&parent, &request);
    if (!status) {
        parent_id = parent.owner;
        resource = request.arg[0];
    }
    device_disconnect(&parent);
    return status;
}

static int driver(const struct aether_bootstrap *boot, bool root,
                  const char *parent) {
    CHECK(!boot->devices && boot->ddi && !boot->management && !boot->initramfs);
    char name[AMBUS_NAME_SIZE];
    if (root) {
        CHECK(!pci(boot, parent));
        usnprintf(name, sizeof(name), "probe/%s", parent);
    } else {
        struct ddi_discovery discovery;
        CHECK(!ddi_subscribe(&discovery));
        CHECK(!ddi_discover(&discovery, probe, (void *)parent));
        CHECK(discovery.count == 1 && parent_id);
        ddi_unsubscribe(&discovery);
        struct aether_device_info info;
        CHECK(ddi_resource_at(0, &info) == AETHER_NOT_FOUND);
        CHECK(ddi_open(boot->ddi, (uint32_t)resource) == AETHER_DENIED);
        CHECK(umatches("probe/*", parent));
        usnprintf(name, sizeof(name), "leaf/%s", parent + sizeof("probe/") - 1);
    }
    static const struct device_ops ops = {.protocol = TEST_PROTOCOL,
                                          .control = rpc};
    struct device_server server;
    CHECK(!device_server_open(&server, boot->endpoint, name, &ops));
    while (!quit) {
        CHECK(!device_server_poll(&server));
        if (!quit)
            CHECK(!device_server_wait(&server, AETHER_WAIT_FOREVER));
    }
    device_server_close(&server);
    return AETHER_OK;
}

static int answer(struct device_port *port, unsigned operation,
                  const char *name, const char *after,
                  struct ambus_control *reply) {
    aether_handle_t bus = aether_entry_bootstrap()->endpoint;
    int status;
    do {
        switch (operation) {
        case AMBUS_REGISTER:
            status = ambus_register(bus, port->channel, name, 1);
            break;
        case AMBUS_LOOKUP:
            status = ambus_lookup(bus, port->channel, name, 1);
            break;
        default:
            status = ambus_enumerate(bus, port->channel, name, after, 1);
            break;
        }
        if (status == AETHER_BUSY)
            (void)aether_yield();
    } while (status == AETHER_BUSY);
    if (status)
        return status;
    for (;;) {
        struct aether_completion c;
        aether_handle_t handle;
        status = aether_queue_receive(port->queue, port->mapping, &c, &handle);
        if (status == AETHER_BUSY) {
            CHECK(!aether_queue_wait(port->queue, port->mapping,
                                     AETHER_WAIT_FOREVER));
            continue;
        }
        CHECK(!status && !ambus_decode(&c, reply) &&
              reply->operation == operation);
        if (handle)
            (void)aether_destroy_handle(handle);
        return reply->status;
    }
}

static int client(const struct aether_bootstrap *boot) {
    CHECK(!boot->devices && !boot->ddi && !boot->management &&
          !boot->initramfs);
    struct device_port port;
    CHECK(!device_port_open(&port));
    struct ambus_control reply;
    CHECK(answer(&port, AMBUS_REGISTER, "probe/spoof", NULL, &reply) ==
          AETHER_DENIED);
    CHECK(!answer(&port, AMBUS_REGISTER, AMBUS_SESSION_PREFIX "probe/spoof",
                  NULL, &reply));
    CHECK(!answer(&port, AMBUS_LOOKUP, AMBUS_SESSION_PREFIX "probe/spoof", NULL,
                  &reply));
    CHECK(answer(&port, AMBUS_ENUMERATE, "probe/", NULL, &reply) ==
          AETHER_NOT_FOUND);
    /* Repeated demand for a family must not duplicate existing children. */
    for (int i = 0; i < 3; ++i)
        CHECK(answer(&port, AMBUS_LOOKUP, "leaf/all", NULL, &reply) ==
              AETHER_NOT_FOUND);
    struct device_session leaves[2];
    char names[2][AMBUS_NAME_SIZE];
    struct device_rpc identity[2];
    /* The two drivers can finish registering in either byte order. */
    for (;;) {
        size_t found = 0;
        for (; found < 2; ++found) {
            int status = answer(&port, AMBUS_ENUMERATE, "leaf/",
                                found ? names[found - 1] : NULL, &reply);
            if (status == AETHER_NOT_FOUND)
                break;
            CHECK(!status);
            memcpy(names[found], reply.name, AMBUS_NAME_SIZE);
        }
        if (found == 2)
            break;
        (void)aether_wait_queues(
            NULL, 0, (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + 1000000);
    }
    for (size_t i = 0; i < 2; ++i) {
        CHECK(!device_connect(&leaves[i], boot->endpoint, names[i],
                              TEST_PROTOCOL, 0, 0));
        identity[i] = (struct device_rpc){.method = IDENTIFY};
        CHECK(!device_control(&leaves[i], &identity[i]));
    }
    CHECK(leaves[0].owner != leaves[1].owner &&
          identity[0].arg[0] != identity[1].arg[0] &&
          identity[0].arg[1] != identity[1].arg[1]);
    CHECK(answer(&port, AMBUS_ENUMERATE, "leaf/", names[1], &reply) ==
          AETHER_NOT_FOUND);
    char parent[AMBUS_NAME_SIZE];
    usnprintf(parent, sizeof(parent), "probe/%s",
              names[0] + sizeof("leaf/") - 1);
    struct device_session disk;
    CHECK(!device_connect(&disk, boot->endpoint, parent, TEST_PROTOCOL, 0, 0));
    CHECK(disk.owner == identity[0].arg[1]);
    CHECK(!device_control(&disk, &(struct device_rpc){.method = UNPLUG}));
    device_disconnect(&disk);
    while (!aether_channel_status(leaves[0].channel))
        (void)aether_wait_queues(
            NULL, 0, (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + 10000000);
    CHECK(aether_channel_status(leaves[0].channel) == AETHER_CLOSED);
    CHECK(!device_control(&leaves[1], &identity[1]));
    device_disconnect(&leaves[0]);
    device_disconnect(&leaves[1]);
    device_port_close(&port);
    const char ok[] =
        "topology: lazy PCI grants, per-parent binding and removal passed";
    return aether_log_print(AETHER_LOG_INFO, ok, sizeof(ok) - 1);
}

int aether_main(const struct aether_bootstrap *boot) {
    if (boot->argument_count == 1)
        return client(boot);
    CHECK(boot->argument_count == 3);
    const char *const *args = (const void *)(uintptr_t)boot->argv;
    return driver(boot, uequal(args[1], "pci"), args[2]);
}
