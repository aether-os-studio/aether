#include <aether/input.h>
#include <aether/string.h>
#include <stdbool.h>

_Static_assert(sizeof(struct aether_input_control) == AETHER_IPC_CONTROL_SIZE,
               "input control ABI");

int aether_input_request(aether_handle_t endpoint, aether_handle_t reply,
                         uint32_t operation, uint32_t device, uint64_t length,
                         uint64_t cookie) {
    if (endpoint == 0 || reply == 0)
        return AETHER_INVALID;
    if (operation < AETHER_INPUT_COUNT ||
        operation > AETHER_INPUT_OPERATION_MAX)
        return AETHER_INVALID;
    /* Only a read asks for a number of events; the other two take their length
     * from the service, and a caller that named one would be describing a
     * buffer it did not make. */
    if (operation != AETHER_INPUT_READ && length != 0)
        return AETHER_INVALID;
    struct aether_input_control control = {.version = AETHER_INPUT_VERSION,
                                           .operation = operation,
                                           .device = device,
                                           .length = length};
    /* The reply channel is the whole of what a request names besides what it
     * wants: the answer has nowhere else to go, and the buffer it lands in is
     * the service's to make. */
    struct aether_message message = {.capability = reply,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

int aether_input_decode(const struct aether_completion *completion,
                        struct aether_input_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AETHER_INPUT_VERSION)
        return AETHER_NOT_SUPPORTED;
    for (unsigned int index = 0; index < 5; ++index)
        if (control->reserved[index] != 0)
            return AETHER_INVALID;
    return AETHER_OK;
}
