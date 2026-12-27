#include <aether/block.h>
#include <aether/boot.h>
#include <aether/input.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <drmdrv.h>

static int gone(aether_handle_t channel, const char *message) {
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(8000000000);
    int status;
    while ((status = aether_channel_status(channel)) == AETHER_OK) {
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= deadline)
            return AETHER_TIMED_OUT;
        (void)aether_wait_queues(NULL, 0, now + UINT64_C(10000000));
    }
    if (status != AETHER_CLOSED)
        return AETHER_FAULT;
    return aether_log_print(AETHER_LOG_INFO, message, strlen(message));
}

int aether_main(const struct aether_bootstrap *boot) {
    struct block_session disk;
    int status =
        block_connect(&disk, boot->endpoint, "block/0", BLOCK_STABLE_ID);
    if (status)
        return status;
    char name[AMBUS_NAME_SIZE];
    aether_block_name(name, "block", disk.identifier, true);
    if (memcmp(name, "block/id/01000000000000000000000000000000",
               sizeof("block/id/01000000000000000000000000000000")) ||
        disk.sectors != 2048 || !disk.window)
        return AETHER_INVALID;

    struct device_session input;
    struct device_rpc count = {.method = AETHER_INPUT_COUNT};
    struct device_lane *events;
    if (device_connect(&input, boot->endpoint, "input/0", AETHER_INPUT_VERSION,
                       AETHER_INPUT_EVENTS, 0) ||
        device_attach(&input, 0, DEVICE_FROM_DRIVER, AETHER_PAGE_SIZE,
                      &events) ||
        device_control(&input, &count) || count.arg[0] != 1)
        return AETHER_FAULT;

    int64_t endpoint =
        ambus_resolve(boot->endpoint, "display/0", UINT64_C(3000000000));
    if (endpoint < 0)
        return (int)endpoint;
    struct drmdrv card;
    struct aether_display_identity identity;
    if (drmdrv_open(&card, (aether_handle_t)endpoint, 1) ||
        drmdrv_identity(&card, &identity) != AETHER_BUSY ||
        drmdrv_identity(&card, &identity) ||
        memcmp(identity.name, "displaygone's card",
               sizeof("displaygone's card")))
        return AETHER_FAULT;

    /* A live endpoint may never reply. Its timeout spans the disconnections
     * so a stalled RPC cannot prevent this client detecting any of them. */
    struct device_port idle;
    struct device_session stalled;
    if (device_port_open(&idle) ||
        device_connect_at(&stalled, idle.channel, BLOCK_PROTOCOL, 0, 0) !=
            AETHER_TIMED_OUT)
        return AETHER_FAULT;
    device_port_close(&idle);

    status = gone(disk.device.channel,
                  "block: block/id/01000000000000000000000000000000 is gone");
    device_disconnect(&disk.device);
    if (!status)
        status = gone(input.channel, "input: the input service is gone");
    device_disconnect(&input);
    if (!status)
        status = gone(card.session, "drm: display/0 is gone");
    drmdrv_close(&card);
    return status;
}
