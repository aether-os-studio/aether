#include <aether/net-link.h>
#include <aether/syscall.h>
#include <aether/string.h>

int aether_link_send(aether_handle_t channel,
                     struct aether_link_message control, uint64_t cookie,
                     aether_handle_t object, uint32_t rights, uint32_t length) {
    control.version = AETHER_LINK_VERSION;
    struct aether_message message = {.cookie = cookie,
                                     .capability = object,
                                     .rights = rights,
                                     .length = length,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(channel, &message);
}

int aether_link_send_frame(aether_handle_t channel, uint32_t operation,
                           uint64_t cookie, const void *bytes,
                           uint32_t length) {
    int64_t memory =
        aether_memory_create(length, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int r = aether_memory_write((aether_handle_t)memory, 0, bytes, length);
    if (!r)
        r = aether_link_send(
            channel, (struct aether_link_message){.operation = operation},
            cookie, (aether_handle_t)memory, AETHER_RIGHT_READ, length);
    (void)aether_destroy_handle((aether_handle_t)memory);
    return r;
}

int aether_link_decode(const struct aether_completion *c,
                       struct aether_link_message *control) {
    if (c->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, c->control, sizeof(*control));
    return control->version == AETHER_LINK_VERSION ? AETHER_OK : AETHER_INVALID;
}
