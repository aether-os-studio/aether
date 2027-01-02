#include "command.h"
#include <aether/bus-control.h>
#include <aether/monitor.h>

static int service(void *context, const char *name, aether_handle_t endpoint) {
    (void)context;
    (void)endpoint;
    return print("service %s\n", name);
}

static int topology(struct device_session *bus) {
    for (uint64_t cursor = 0;; ++cursor) {
        struct device_rpc rpc = {.method = BUS_NODE, .arg = {cursor}};
        int status = device_control(bus, &rpc);
        if (status == AETHER_NOT_FOUND)
            break;
        if (status)
            return status;
        status = print(
            "device %llu kind=%llu pci=%04llx:%04llx",
            (unsigned long long)rpc.arg[1], (unsigned long long)rpc.arg[3],
            (unsigned long long)rpc.arg[4], (unsigned long long)rpc.arg[5]);
        if (!status && rpc.arg[2] != BUS_VIRTUAL)
            status = print(" parent=%llu", (unsigned long long)rpc.arg[2]);
        if (!status)
            status = print("\n");
        if (status)
            return status;
    }
    uint64_t cursor = 0;
    for (;;) {
        struct device_rpc rpc = {.method = BUS_DRIVER, .arg = {cursor}};
        int status = device_control(bus, &rpc);
        if (status == AETHER_NOT_FOUND)
            return AETHER_OK;
        if (status)
            return status;
        cursor = rpc.arg[0];
        status = print("driver %llu", (unsigned long long)cursor);
        if (!status && rpc.arg[1])
            status = print(" parent=%llu", (unsigned long long)rpc.arg[1]);
        if (!status && rpc.arg[2] != BUS_VIRTUAL)
            status = print(" device=%llu", (unsigned long long)rpc.arg[2]);
        if (!status)
            status = print("\n");
        if (status)
            return status;
    }
}

int command(int argc, const char *const *argv) {
    if (argc > 2)
        return error("usage: ambustree [PREFIX]", AETHER_INVALID);
    int status = AETHER_OK;
    if (argc == 1) {
        struct device_session bus = {0};
        status = device_connect(&bus, boot->endpoint, BUS_CONTROL_SERVICE,
                                BUS_CONTROL_PROTOCOL, 0, 0);
        if (!status) {
            status = topology(&bus);
            device_disconnect(&bus);
        }
    }
    if (!status)
        status = ambus_visit(boot->endpoint, argc == 2 ? argv[1] : "", service,
                             NULL);
    if (!status && argc == 1)
        status =
            ambus_visit(boot->endpoint, AMBUS_SESSION_PREFIX, service, NULL);
    return status ? error("ambus", status) : AETHER_OK;
}
