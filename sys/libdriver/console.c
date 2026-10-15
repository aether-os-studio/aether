#include <aether/console.h>
#include <aether/terminal.h>
#include <aether/string.h>
#include <stdbool.h>

_Static_assert(sizeof(struct aether_console_control) == AETHER_IPC_CONTROL_SIZE,
               "console control ABI");

int aether_console_connect(aether_handle_t endpoint, aether_handle_t reply,
                           uint32_t access, uint64_t cookie) {
    if (access == 0 ||
        (access & ~(AETHER_CONSOLE_READABLE | AETHER_CONSOLE_WRITABLE |
                    AETHER_CONSOLE_CONTROLLABLE)) != 0)
        return AETHER_INVALID;
    struct aether_console_control control = {.version = AETHER_CONSOLE_VERSION,
                                             .operation =
                                                 AETHER_CONSOLE_CONNECT,
                                             .flags = access};
    struct aether_message message = {.capability = reply,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(endpoint, &message);
}

int aether_console_request(aether_handle_t session, uint32_t operation,
                           aether_handle_t memory, uint64_t offset,
                           uint32_t length, uint32_t flags, uint64_t cookie) {
    bool input = operation == AETHER_CONSOLE_READ ||
                 operation == AETHER_CONSOLE_TERMINAL;
    if ((flags & ~AETHER_CONSOLE_NONBLOCK) != 0 ||
        (operation != AETHER_CONSOLE_READ &&
         operation != AETHER_CONSOLE_WRITE &&
         operation != AETHER_CONSOLE_TERMINAL &&
         operation != AETHER_CONSOLE_BIND_TERMINAL &&
         operation != AETHER_CONSOLE_CLOSE &&
         operation != AETHER_CONSOLE_CANCEL) ||
        (operation == AETHER_CONSOLE_TERMINAL &&
         (flags != 0 || length != sizeof(struct aether_terminal))) ||
        (operation == AETHER_CONSOLE_BIND_TERMINAL &&
         (flags != 0 || offset != 0 ||
          length < sizeof(struct aether_terminal_route))) ||
        (operation == AETHER_CONSOLE_CLOSE || operation == AETHER_CONSOLE_CANCEL
             ? memory != 0 || offset != 0 || length != 0 || flags != 0
             : memory == 0 || length == 0 ||
                   length > AETHER_CONSOLE_MAX_TRANSFER))
        return AETHER_INVALID;
    struct aether_console_control control = {.version = AETHER_CONSOLE_VERSION,
                                             .operation = operation,
                                             .flags = flags,
                                             .length = length};
    struct aether_message message = {
        .memory = memory,
        .offset = offset,
        .length = length,
        .cookie = cookie,
        .control_length = sizeof(control),
        .rights = memory == 0 ? 0
                              : AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
                                    (input ? AETHER_RIGHT_WRITE : 0U)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(session, &message);
}

int aether_console_decode(const struct aether_completion *completion,
                          struct aether_console_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AETHER_CONSOLE_VERSION)
        return AETHER_NOT_SUPPORTED;
    for (unsigned int index = 0; index < 5; ++index)
        if (control->reserved[index] != 0)
            return AETHER_INVALID;
    return AETHER_OK;
}
