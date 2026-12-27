#include <aether/block.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>

int aether_main(const struct aether_bootstrap *boot) {
    struct block_session session;
    int status = block_connect(&session, boot->endpoint, "block/0",
                               BLOCK_COMMIT | BLOCK_BARRIER);
    if (status)
        return status;
    uint32_t length = session.max_transfer;
    uint8_t *buffer = device_window(session.window, 0, length);
    if (!buffer || device_window(session.window, session.window->capacity, 1) ||
        device_window(session.window, SIZE_MAX, 2))
        return AETHER_INVALID;
    for (unsigned int round = 0; round < 70; ++round) {
        for (unsigned int index = 0; index < length; ++index)
            buffer[index] = (uint8_t)(index * 17U + round);
        status = block_transfer(&session, BLOCK_COMMIT_SECTORS, 128, 0, length);
        if (status)
            return status;
        memset(buffer, 0, length);
        status = block_transfer(&session, BLOCK_FETCH_SECTORS, 128, 0, length);
        if (status)
            return status;
        for (unsigned int index = 0; index < length; ++index)
            if (buffer[index] != (uint8_t)(index * 17U + round))
                return AETHER_FAULT;
    }
    if (block_transfer(&session, BLOCK_FETCH_SECTORS, session.sectors, 0,
                       BLOCK_SECTOR_BYTES) != AETHER_INVALID)
        return AETHER_FAULT;
    status = block_transfer(&session, BLOCK_SYNC, 0, 0, 0);
    device_disconnect(&session.device);
    if (status)
        return status;
    const char success[] = "block: read/write/flush and ring wrap passed";
    return aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
}
