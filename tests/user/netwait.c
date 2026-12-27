/* Waits for a network service that does not exist yet: the subscription is in
 * place first, so only the bus saying the name appeared can wake this. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/syscall.h>

#define WAIT_TIMEOUT UINT64_C(10000000000)
#define READY_NAME "netwait/ready"

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return (int)queue;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    if (address < 0)
        return (int)address;
    int64_t channel = aether_channel_create((uint64_t)queue);
    if (channel < 0)
        return (int)channel;
    if (ambus_watch(bootstrap->endpoint, (uint64_t)channel, "net/0", 0) !=
        AETHER_OK) {
        static const char text[] = "netwait: watch failed";
        (void)aether_log_print(AETHER_LOG_ERROR, text, sizeof(text) - 1);
        return AETHER_FAULT;
    }
    /* The boot waits for this name, so the service that follows is started
     * after the subscription above, whenever that is. */
    if (ambus_register(bootstrap->endpoint, (uint64_t)channel, READY_NAME, 0) !=
        AETHER_OK) {
        static const char text[] = "netwait: register failed";
        (void)aether_log_print(AETHER_LOG_ERROR, text, sizeof(text) - 1);
        return AETHER_FAULT;
    }
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "net/0", WAIT_TIMEOUT);
    if (endpoint < 0)
        return (int)endpoint;
    const char success[] = "net-late: the network service was waited for";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    (void)aether_destroy_handle((uint64_t)endpoint);
    return AETHER_OK;
}
