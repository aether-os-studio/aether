#include "netserver.h"
#include "wifi.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/cpu.h>
#include <aether/ipc.h>
#include <aether/net-link.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <aether/wireless.h>

static struct net_service service;

static int discover_devices(const struct aether_bootstrap *bootstrap) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &info, sizeof(info));
        if (copied == 0)
            return AETHER_OK;
        if (copied != sizeof(info))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        struct net_interface *iface = ucalloc(1, sizeof(*iface));
        if (iface == NULL)
            return AETHER_NO_MEMORY;
        int result = net_device_open(&iface->device, bootstrap->devices, &info);
        if (result == AETHER_NOT_FOUND || result == AETHER_NOT_SUPPORTED) {
            ufree(iface);
            continue;
        }
        if (result != AETHER_OK) {
            ufree(iface);
            return result;
        }
        iface->identity = info;
        result = net_interface_start(&service, iface);
        if (result != AETHER_OK) {
            net_device_stop(&iface->device);
            ufree(iface);
            return result;
        }
    }
}

static int publish(aether_handle_t bus, aether_handle_t channel,
                   const char *name, uint64_t cookie) {
    uint64_t registration_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000000);
    int result;
    do {
        result = ambus_register(bus, channel, name, cookie);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
                 registration_deadline);
    if (result == AETHER_BUSY)
        return AETHER_TIMED_OUT;
    return result;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->endpoint == 0 ||
        bootstrap->devices == 0)
        return AETHER_INVALID;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_INVALID;
    service.page_size = kernel.page_size;
    service.bus = bootstrap->endpoint;
    const char *const *arguments = (const void *)(uintptr_t)bootstrap->argv;
    for (uint32_t i = 1; i < bootstrap->argument_count; ++i)
        if (strlen(arguments[i]) == sizeof("--dhcp") - 1 &&
            memcmp(arguments[i], "--dhcp", sizeof("--dhcp")) == 0)
            service.standalone_dhcp = true;
    int result = net_stack_init(&service);
    if (result != AETHER_OK)
        return result;
    int64_t handle = aether_queue_create(256);
    if (handle < 0)
        return (int)handle;
    service.queue = (aether_handle_t)handle;
    handle = aether_queue_map(service.queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    service.mapping = (uintptr_t)handle;
    const struct aether_queue_header *header = (void *)service.mapping;
    service.mapping_size = header->mapping_size;
    handle = aether_channel_create_tagged(service.queue, 0);
    if (handle < 0)
        return (int)handle;
    service.endpoint = (aether_handle_t)handle;
    result = discover_devices(bootstrap);
    if (result == AETHER_OK)
        result = net_usb_start(&service);
    if (result != AETHER_OK)
        return result;
    const char ready[] = "net: lwIP service ready";
    if (bootstrap->management) {
        int64_t factory =
            aether_channel_create_tagged(service.queue, NET_LINK_FACTORY_TAG);
        if (factory < 0)
            return (int)factory;
        result = publish(bootstrap->management, (aether_handle_t)factory,
                         AETHER_LINK_SERVICE, 2);
        (void)aether_destroy_handle((aether_handle_t)factory);
        if (result != AETHER_OK)
            return result;
        factory = net_wifi_start();
        if (factory < 0)
            return (int)factory;
        result = publish(bootstrap->management, (aether_handle_t)factory,
                         AETHER_WIFI_SERVICE, 3);
        (void)aether_destroy_handle((aether_handle_t)factory);
        if (result != AETHER_OK)
            return result;
        factory = aether_channel_create_tagged(service.queue,
                                               NET_CONTROL_FACTORY_TAG);
        if (factory < 0)
            return (int)factory;
        result = publish(bootstrap->management, (aether_handle_t)factory,
                         AETHER_NET_CONTROL_SERVICE, 4);
        (void)aether_destroy_handle((aether_handle_t)factory);
        if (result != AETHER_OK)
            return result;
    }
    result = publish(bootstrap->endpoint, service.endpoint, "net/0", 1);
    if (result != AETHER_OK)
        return result;
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    const struct aether_queue_header *discovery =
        (const void *)service.discovery.mapping;
    for (;;) {
        struct aether_queue_wait waits[AETHER_WAIT_MAX_QUEUES];
        waits[0] = (struct aether_queue_wait){service.queue,
                                              aether_queue_sequence(header)};
        waits[1] = (struct aether_queue_wait){service.discovery.queue,
                                              aether_queue_sequence(discovery)};
        size_t count = 2;
        struct aether_queue_wait wifi = net_wifi_observe();
        if (wifi.queue)
            waits[count++] = wifi;
        bool work = net_wifi_poll(&service);
        result = net_usb_poll(&service, aether_clock(AETHER_CLOCK_MONOTONIC));
        if (result != AETHER_OK)
            return result;
        for (struct net_interface *iface = service.interfaces, *next;
             iface != NULL; iface = next) {
            next = iface->next;
            net_interface_poll(&service, iface);
        }
        unsigned budget = 64;
        while (budget-- != 0) {
            struct aether_completion completion;
            aether_handle_t capability = 0;
            int received = aether_queue_receive(service.queue, header,
                                                &completion, &capability);
            if (received == AETHER_BUSY)
                break;
            if (received != AETHER_OK)
                return received;
            struct ambus_control bus;
            if (capability == 0 &&
                ambus_decode(&completion, &bus) == AETHER_OK) {
                if (bus.operation == AMBUS_REGISTER && bus.status != AETHER_OK)
                    return bus.status;
            } else if (completion.tag == NET_LINK_FACTORY_TAG)
                net_link_attach(&service, &completion, capability);
            else
                net_process_request(&service, &completion, capability);
            work = true;
        }
        /* Timers run before the loopback drain: a delayed ACK or FIN a timer
         * queues must not wait for a later wake, as the peer sleeps for it. */
        sys_check_timeouts();
        netif_poll_all();
        for (struct net_interface *iface = service.interfaces; iface != NULL;
             iface = iface->next)
            net_device_kick(&iface->device);
        if (net_service_poll(&service))
            work = true;
        for (struct net_interface *iface = service.interfaces; iface != NULL;
             iface = iface->next)
            net_device_kick(&iface->device);
        if (work)
            continue;
        uint32_t delay = sys_timeouts_sleeptime();
        bool poll_devices = service.probing != NULL;
        for (struct net_interface *iface = service.interfaces; iface != NULL;
             iface = iface->next) {
            aether_handle_t queue = net_link_queue(&iface->device);
            if (queue && count < AETHER_WAIT_MAX_QUEUES)
                waits[count++] =
                    (struct aether_queue_wait){queue, AETHER_QUEUE_WAIT_NEXT};
            else
                poll_devices = true;
        }
        if (poll_devices && delay > 1)
            delay = 1;
        if (delay > 100)
            delay = 100; /* Peer death and a congested reply queue. */
        /* A request is written into a page this side has mapped, so it is
         * looked at rather than waited for: a look costs nothing, where a sleep
         * costs a system call to wake and another to be woken. */
        unsigned int spins = aether_online_cpus() > 1 ? AETHER_IPC_SPIN : 0;
        for (unsigned int spin = 0; spin < spins; ++spin) {
            if (aether_queue_sequence(header) != waits[0].sequence)
                break;
            aether_cpu_relax();
        }
        if (aether_queue_sequence(header) != waits[0].sequence)
            continue;
        (void)aether_wait_queues(
            waits, count,
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                (uint64_t)delay * UINT64_C(1000000));
    }
}
