#include <aether/wireless.h>
#include <aether/string.h>
#include <aether/syscall.h>

int64_t aether_wifi_connect(aether_handle_t factory, aether_handle_t requests,
                            aether_handle_t queue,
                            const struct aether_queue_header *mapping) {
    struct aether_wifi_message command = {.version = AETHER_WIFI_VERSION,
                                          .operation = AETHER_WIFI_REGISTER};
    struct aether_message call = {.capability = requests,
                                  .rights = AETHER_RIGHT_WRITE,
                                  .control_length = sizeof(command)};
    memcpy(call.control, &command, sizeof(command));
    int result = aether_channel_send(factory, &call);
    if (result != AETHER_OK)
        return result;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000000);
    for (;;) {
        struct aether_queue_wait wait = {queue, aether_queue_sequence(mapping)};
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive(queue, mapping, &completion, &capability);
        if (result == AETHER_BUSY) {
            result = aether_wait_queues(&wait, 1, deadline);
            if (result == AETHER_OK || result == AETHER_INTERRUPTED)
                continue;
        }
        if (result != AETHER_OK)
            return result;
        if (completion.control_length == sizeof(command)) {
            memcpy(&command, completion.control, sizeof(command));
            if (command.version == AETHER_WIFI_VERSION &&
                command.operation == AETHER_WIFI_REGISTER) {
                if (capability && completion.flags == AETHER_COMPLETION_CHANNEL)
                    return (int64_t)capability;
                if (!capability && !completion.flags)
                    return (int32_t)command.flags;
            }
        }
        if (capability)
            (void)aether_destroy_handle(capability);
        return AETHER_INVALID;
    }
}

int aether_wifi_send(aether_handle_t channel, struct aether_wifi_message msg,
                     const void *payload, size_t length) {
    msg.version = AETHER_WIFI_VERSION;
    struct aether_message request = {.control_length = sizeof(msg)};
    memcpy(request.control, &msg, sizeof(msg));
    int r = AETHER_OK;
    if (length) {
        int64_t memory =
            aether_memory_create(length, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            return (int)memory;
        request.capability = (aether_handle_t)memory;
        request.length = length;
        request.rights = AETHER_RIGHT_READ;
        r = aether_memory_write(request.capability, 0, payload, length);
    }
    if (!r)
        r = aether_channel_send(channel, &request);
    if (request.capability)
        (void)aether_destroy_handle(request.capability);
    return r;
}

int aether_wifi_decode(const struct aether_completion *c,
                       struct aether_wifi_message *msg) {
    if (c->control_length != sizeof(*msg) || c->offset ||
        c->flags != (c->length ? AETHER_COMPLETION_MEMORY : 0U) ||
        c->length > SIZE_MAX)
        return AETHER_INVALID;
    memcpy(msg, c->control, sizeof(*msg));
    return msg->version == AETHER_WIFI_VERSION ? AETHER_OK : AETHER_INVALID;
}
