#include "bus.h"
#include <aether/ambus.h>
#include <aether/bus-control.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>

struct platform platform;

void bus_log(const char *message, const char *name, int64_t code) {
    char text[AETHER_LOG_LIMIT];
    usnprintf(text, sizeof(text), "bus: %s %s (%lld)", message, name,
              (long long)code);
    (void)aether_log_print(code ? AETHER_LOG_ERROR : AETHER_LOG_INFO, text,
                           strlen(text));
}

static int notices(struct device_port *port, uint64_t *registry) {
    for (uint32_t i = 0; i < port->mapping->capacity; ++i) {
        struct aether_completion c;
        aether_handle_t received;
        int status =
            aether_queue_receive(port->queue, port->mapping, &c, &received);
        if (status)
            return status == AETHER_BUSY ? AETHER_OK : status;
        if (received) {
            (void)aether_destroy_handle(received);
            continue;
        }
        struct ambus_control control;
        if (ambus_decode(&c, &control) || !c.sender_program ||
            (*registry && c.sender_program != *registry))
            continue;
        if (control.operation == AMBUS_REGISTER) {
            if (control.status)
                return control.status;
            if (!*registry && c.cookie == 1) {
                *registry = c.sender_program;
                status = activate(NULL);
                if (status)
                    return status;
                status = ambus_register(platform.boot->endpoint, port->channel,
                                        "bus/ready", 2);
                if (status)
                    return status;
            }
        } else if (*registry && control.operation == AMBUS_DEMAND) {
            reap();
            (void)activate(control.name);
        } else if (*registry && control.operation == AMBUS_NOTICE)
            published(control.name, c.cookie, !control.status);
    }
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (!boot->devices || !boot->management || !boot->endpoint || !boot->ddi ||
        boot->version != AETHER_BOOT_VERSION || boot->argument_count != 2)
        return AETHER_INVALID;
    platform.boot = boot;
    const char *const *args = (const void *)(uintptr_t)boot->argv;
    struct device_port activation;
    int status = uarchive_map(boot, &platform.archive);
    if (!status)
        status = enumerate_platform();
    if (!status)
        status = load_bindings(args[1]);
    if (!status)
        status = device_server_open(&platform.ddi, 0, NULL, &ddi_ops);
    if (!status)
        status = device_server_open(&platform.control, boot->endpoint,
                                    BUS_CONTROL_SERVICE, &bus_control_ops);
    if (!status)
        status = device_port_open(&activation);
    if (!status)
        status = ambus_register(boot->management, activation.channel,
                                AMBUS_ACTIVATOR, 1);
    uint64_t registry = 0, next_reap = 0;
    while (!status) {
        struct device_port *ddi = &platform.ddi.port;
        struct device_port *control = &platform.control.port;
        struct aether_queue_wait wait[] = {
            {activation.queue, aether_queue_sequence(activation.mapping)},
            {ddi->queue, aether_queue_sequence(ddi->mapping)},
            {control->queue, aether_queue_sequence(control->mapping)}};
        status = notices(&activation, &registry);
        if (!status)
            status = device_server_poll(&platform.ddi);
        if (!status)
            status = device_server_poll(&platform.control);
        if (status)
            break;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= next_reap) {
            reap();
            reap_loaded();
            reap_attempts(now);
            next_reap = now + UINT64_C(250000000);
        }
        ddi_notify();
        if (aether_queue_pending(activation.mapping) ||
            aether_queue_pending(ddi->mapping) ||
            aether_queue_pending(control->mapping))
            continue;
        status =
            aether_wait_queues(wait, sizeof(wait) / sizeof(*wait), next_reap);
        if (status == AETHER_TIMED_OUT || status == AETHER_INTERRUPTED)
            status = AETHER_OK;
    }
    bus_log("failed", args[1], status);
    return status;
}
