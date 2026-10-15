#include <aether/stream.h>
#include <aether/string.h>

_Static_assert(sizeof(struct aether_stream_control) == AETHER_IPC_CONTROL_SIZE,
               "stream control ABI");

int aether_stream_connect(aether_handle_t endpoint, aether_handle_t reply,
                          uint32_t protocol, uint32_t access, uint64_t cookie) {
    if (access == 0 ||
        (access & ~(AETHER_STREAM_READABLE | AETHER_STREAM_WRITABLE |
                    AETHER_STREAM_CONTROLLABLE)) != 0)
        return AETHER_INVALID;
    struct aether_stream_control control = {.version = protocol,
                                            .operation = AETHER_STREAM_CONNECT,
                                            .flags = access};
    struct aether_message message = {.capability = reply,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

int aether_stream_request(aether_handle_t session, uint32_t protocol,
                          uint32_t operation, aether_handle_t memory,
                          uint64_t offset, uint32_t length, uint32_t flags,
                          uint64_t cookie) {
    if ((flags & ~AETHER_STREAM_NONBLOCK) != 0 ||
        operation < AETHER_STREAM_READ || operation > AETHER_STREAM_CANCEL ||
        (operation == AETHER_STREAM_CLOSE || operation == AETHER_STREAM_CANCEL
             ? memory != 0 || offset != 0 || length != 0 || flags != 0
             : memory == 0 || length == 0 ||
                   length > AETHER_STREAM_MAX_TRANSFER))
        return AETHER_INVALID;
    struct aether_stream_control control = {.version = protocol,
                                            .operation = operation,
                                            .flags = flags,
                                            .length = length};
    struct aether_message message = {
        .memory = memory,
        .offset = offset,
        .length = length,
        .cookie = cookie,
        .control_length = sizeof(control),
        .rights =
            memory == 0 ? 0
            : operation == AETHER_STREAM_WRITE
                ? AETHER_RIGHT_MAP | AETHER_RIGHT_READ
                : AETHER_RIGHT_MAP | AETHER_RIGHT_READ | AETHER_RIGHT_WRITE};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_stream_decode(const struct aether_completion *completion,
                         uint32_t protocol,
                         struct aether_stream_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != protocol)
        return AETHER_NOT_SUPPORTED;
    for (size_t index = 0; index < 5; ++index)
        if (control->reserved[index] != 0)
            return AETHER_INVALID;
    return AETHER_OK;
}
