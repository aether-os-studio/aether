#include <aether/block.h>
#include <aether/string.h>

_Static_assert(sizeof(struct aether_block_control) == AETHER_IPC_CONTROL_SIZE,
               "block control ABI");

int aether_block_connect(aether_handle_t endpoint, aether_handle_t reply,
                         uint64_t cookie) {
    struct aether_block_control control = {.version = AETHER_BLOCK_VERSION,
                                           .operation = AETHER_BLOCK_CONNECT};
    struct aether_message message = {.capability = reply,
                                     .cookie = cookie,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

int aether_block_request(aether_handle_t session, uint32_t operation,
                         uint64_t sector, aether_handle_t memory,
                         uint64_t offset, uint32_t length, uint64_t cookie) {
    if ((operation == AETHER_BLOCK_READ || operation == AETHER_BLOCK_WRITE)
            ? memory == 0 || length == 0 ||
                  length > AETHER_BLOCK_MAX_TRANSFER || length % 512 != 0
            : memory != 0 || offset != 0 || length != 0 || sector != 0)
        return AETHER_INVALID;
    struct aether_block_control control = {.version = AETHER_BLOCK_VERSION,
                                           .operation = operation,
                                           .sector = sector,
                                           .length = length};
    struct aether_message message = {
        .memory = memory,
        .cookie = cookie,
        .offset = offset,
        .length = length,
        .control_length = sizeof(control),
        .rights = memory == 0
                      ? 0
                      : AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
                            (operation == AETHER_BLOCK_READ ? AETHER_RIGHT_WRITE
                                                            : 0U)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_block_decode(const struct aether_completion *completion,
                        struct aether_block_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AETHER_BLOCK_VERSION || control->reserved[0] != 0 ||
        control->reserved[1] != 0)
        return AETHER_NOT_SUPPORTED;
    return AETHER_OK;
}
