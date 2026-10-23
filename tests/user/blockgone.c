/* A block device that goes away: it registers, answers the connect that makes
 * it a device, then gives its queue up, leaving the name unanswered. */

#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define LIFETIME INT64_C(3000000000)
#define SECTORS UINT64_C(2048)

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return (int)queue;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    if (address < 0)
        return (int)address;
    const struct aether_queue_header *mapping = (void *)(uintptr_t)address;
    int64_t endpoint = aether_channel_create((uint64_t)queue);
    if (endpoint < 0)
        return (int)endpoint;
    if (ambus_register(bootstrap->endpoint, (uint64_t)endpoint, "block/0", 1) !=
        AETHER_OK)
        return AETHER_FAULT;
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + LIFETIME;
    bool served = false;
    for (;;) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= deadline)
            break;
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive((uint64_t)queue, mapping, &completion,
                                          &capability);
        if (result != AETHER_OK) {
            if (result != AETHER_BUSY)
                break;
            (void)aether_wait_queues(NULL, 0,
                                     (uint64_t)(now + INT64_C(100000000)));
            continue;
        }
        struct aether_block_control control;
        if (!served && capability != 0 &&
            completion.flags == AETHER_COMPLETION_CHANNEL &&
            aether_block_decode(&completion, &control) == AETHER_OK &&
            control.operation == AETHER_BLOCK_CONNECT && control.status == 0) {
            /* The session is what the device is reached by, so it is made and
             * handed over with the answer that makes the device. */
            int64_t session_queue = aether_queue_create(8);
            int64_t session =
                session_queue < 0
                    ? session_queue
                    : aether_channel_create((uint64_t)session_queue);
            if (session < 0)
                return (int)session;
            struct aether_block_control answer = {
                .version = AETHER_BLOCK_VERSION,
                .operation = AETHER_BLOCK_CONNECT,
                .flags = AETHER_BLOCK_CAN_FLUSH | AETHER_BLOCK_IDENTIFIED,
                .identifier = {1},
                .sectors = SECTORS,
                .max_transfer = AETHER_BLOCK_MAX_TRANSFER,
                .depth = 1};
            struct aether_message message = {.capability = (uint64_t)session,
                                             .cookie = completion.cookie,
                                             .rights = AMBUS_CHANNEL_RIGHTS,
                                             .control_length = sizeof(answer)};
            memcpy(message.control, &answer, sizeof(answer));
            if (aether_channel_send(capability, &message) != AETHER_OK)
                return AETHER_FAULT;
            served = true;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    if (served) {
        const char ready[] = "blockgone: the device answered and now goes away";
        (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    }
    /* The queue goes with the program, and with it every channel to it: that
     * is what the bus reads as the device having been taken away. */
    (void)aether_destroy_handle((uint64_t)queue);
    return AETHER_OK;
}
