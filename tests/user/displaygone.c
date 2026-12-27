/* A display that goes away: it registers, becomes ready after the first
 * identity probe, then gives its queue up once its nodes are published. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define REPLY_RIGHTS (AETHER_RIGHT_READ | AETHER_RIGHT_MAP)

/* How long the display stays after answering for its card, so the services
 * going away are reported in the order the boot started them. */
#define LINGER INT64_C(4000000000)

/* The answer to the connection request: the session is a second channel over
 * the same queue, which is what the display's own requests arrive on. */
static void connected(aether_handle_t recipient, uint64_t cookie,
                      aether_handle_t session) {
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_CONNECT,
                                             .status = AETHER_OK};
    struct aether_message response = {.capability = (uint64_t)session,
                                      .cookie = cookie,
                                      .rights = AMBUS_CHANNEL_RIGHTS,
                                      .control_length = sizeof(control)};
    memcpy(response.control, &control, sizeof(control));
    (void)aether_channel_send(recipient, &response);
}

static void identity_busy(aether_handle_t recipient, uint64_t cookie) {
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_IDENTITY,
                                             .status = AETHER_BUSY};
    struct aether_message response = {.cookie = cookie,
                                      .control_length = sizeof(control)};
    memcpy(response.control, &control, sizeof(control));
    (void)aether_channel_send(recipient, &response);
}

/* What the display says it is, in the memory the answer carries. */
static void identified(aether_handle_t recipient, uint64_t cookie) {
    size_t size = 4096U;
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return;
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((aether_handle_t)memory);
        return;
    }
    struct aether_display_identity *identity = (void *)(uintptr_t)address;
    memset(identity, 0, sizeof(*identity));
    const char name[] = "displaygone's card";
    const char date[] = "20261016";
    const char description[] = "a card that goes away";
    memcpy(identity->name, name, sizeof(name) - 1);
    memcpy(identity->date, date, sizeof(date) - 1);
    memcpy(identity->description, description, sizeof(description) - 1);
    (void)aether_unmap(0, (uint64_t)address, size);
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_IDENTITY,
                                             .status = AETHER_OK};
    control.arguments[0] = size;
    struct aether_message response = {.capability = (uint64_t)memory,
                                      .cookie = cookie,
                                      .length = size,
                                      .rights = REPLY_RIGHTS,
                                      .control_length = sizeof(control)};
    memcpy(response.control, &control, sizeof(control));
    (void)aether_channel_send(recipient, &response);
    (void)aether_destroy_handle((aether_handle_t)memory);
}

/* Stand still for a while, which is long enough for the bus to have read this
 * service's own name as answered. */
static void linger(void) {
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + LINGER;
    while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_wait_queues(NULL, 0, (uint64_t)deadline);
}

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
    int result;
    do {
        result = ambus_register(bootstrap->endpoint, (uint64_t)endpoint,
                                "display/0", 1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY);
    if (result != AETHER_OK)
        return result;
    aether_handle_t session = 0;
    /* The channel the answers go back on, which is the one the connection
     * request offered. */
    aether_handle_t recipient = 0;
    bool ready = false;
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive((uint64_t)queue, mapping, &completion,
                                      &capability);
        if (result == AETHER_CLOSED)
            return AETHER_OK;
        if (result != AETHER_OK) {
            (void)aether_queue_wait(
                (uint64_t)queue, mapping,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    INT64_C(100000000));
            continue;
        }
        struct aether_display_control control;
        if (completion.control_length != sizeof(control) ||
            aether_display_decode(&completion, &control) != AETHER_OK) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (control.operation == AETHER_DISPLAY_CONNECT) {
            if (capability != 0) {
                if (recipient != 0)
                    (void)aether_destroy_handle(recipient);
                recipient = capability;
                capability = 0;
            }
            if (session == 0)
                session =
                    (aether_handle_t)aether_channel_create((uint64_t)queue);
            if (recipient != 0 && session > 0)
                connected(recipient, completion.cookie, session);
        } else if (control.operation == AETHER_DISPLAY_IDENTITY) {
            if (ready) {
                if (recipient != 0)
                    identified(recipient, completion.cookie);
                const char left[] =
                    "displaygone: the card answered and now goes away";
                (void)aether_log_print(AETHER_LOG_INFO, left, sizeof(left) - 1);
                linger();
                break;
            }
            if (recipient != 0)
                identity_busy(recipient, completion.cookie);
            ready = true;
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    /* The queue goes with the program, and with it every channel to it: that
     * is what the bus reads as the display having been taken away. */
    (void)aether_destroy_handle((uint64_t)queue);
    return AETHER_OK;
}
