#include <aether/boot.h>
#include <aether/display.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <stdbool.h>

_Static_assert(sizeof(struct aether_display_control) == AETHER_IPC_CONTROL_SIZE,
               "display control ABI");

/* Which program is asking, as the kernel numbers it. */
static uint64_t display_identity(void) {
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    struct aether_thread_info info = {0};
    if (bootstrap == NULL ||
        aether_thread_info(bootstrap->self, &info) != AETHER_OK)
        return 0;
    return info.identifier;
}

int aether_display_connect(aether_handle_t endpoint, aether_handle_t reply,
                           uint32_t role, uint64_t cookie) {
    return aether_display_connect_for(endpoint, reply, role, cookie,
                                      display_identity());
}

int aether_display_connect_for(aether_handle_t endpoint, aether_handle_t reply,
                               uint32_t role, uint64_t cookie,
                               uint64_t identity) {
    if (role != AETHER_DISPLAY_CONSOLE && role != AETHER_DISPLAY_MASTER &&
        role != AETHER_DISPLAY_RENDER)
        return AETHER_INVALID;
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_CONNECT,
                                             .flags = role};
    control.arguments[0] = identity;
    struct aether_message message = {.capability = reply,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

int aether_display_request_memory(aether_handle_t session, uint32_t operation,
                                  aether_handle_t memory, uint64_t length,
                                  uint64_t cookie, const uint64_t *arguments) {
    if (arguments == NULL || memory == 0 || length == 0 ||
        operation <= AETHER_DISPLAY_CONNECT ||
        operation > AETHER_DISPLAY_OPERATION_MAX)
        return AETHER_INVALID;
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation = operation};
    for (unsigned int index = 0; index < AETHER_DISPLAY_SLOTS; ++index)
        control.arguments[index] = arguments[index];
    /* What the receiver is granted is what is asked for here, and the kernel
     * insists the sender hold it too -- so this is the least a server needs to
     * answer the request, and nothing more. */
    struct aether_message message = {.memory = memory,
                                     .length = length,
                                     .rights = AETHER_RIGHT_INSPECT,
                                     .cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_display_request(aether_handle_t session, uint32_t operation,
                           uint64_t cookie, const uint64_t *arguments) {
    /* CONNECT is not a request: it is the one thing a client says before it
     * has a connection to say anything on. */
    if (arguments == NULL || operation <= AETHER_DISPLAY_CONNECT ||
        operation > AETHER_DISPLAY_OPERATION_MAX)
        return AETHER_INVALID;
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation = operation};
    for (unsigned int index = 0; index < AETHER_DISPLAY_SLOTS; ++index)
        control.arguments[index] = arguments[index];
    struct aether_message message = {.cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_display_decode(const struct aether_completion *completion,
                          struct aether_display_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AETHER_DISPLAY_VERSION)
        return AETHER_NOT_SUPPORTED;
    return AETHER_OK;
}
