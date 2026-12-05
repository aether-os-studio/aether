#include <aether/wireless.h>
#include <aether/string.h>
#include <aether/syscall.h>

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
