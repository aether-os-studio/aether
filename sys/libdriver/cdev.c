#include <aether/cdev.h>
#include <aether/string.h>
#include <aether/syscall.h>

/* A channel is only written to; every other capability here is memory, which
 * the receiver maps and may hand on. */
static uint32_t capability_rights(uint32_t operation) {
    switch (operation) {
    case AETHER_CDEV_SHARE:
        return AETHER_CDEV_SHARE_RIGHTS;
    case AETHER_CDEV_OPEN:
    case AETHER_CDEV_REOPEN:
        return AETHER_RIGHT_WRITE;
    case AETHER_CDEV_ATTACH:
    case AETHER_CDEV_MMAP:
    case AETHER_CDEV_FD_MEMORY:
    case AETHER_CDEV_FD_EXPORT:
    case AETHER_CDEV_NODES:
    case AETHER_CDEV_READ:
    case AETHER_CDEV_ANSWER:
        return AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP |
               AETHER_RIGHT_INSPECT | AETHER_RIGHT_TRANSFER |
               AETHER_RIGHT_DUPLICATE;
    default:
        return AETHER_RIGHT_WRITE;
    }
}

int aether_cdev_send(aether_handle_t channel, uint32_t operation,
                     int32_t status, aether_handle_t capability,
                     uint64_t length, uint64_t cookie,
                     const uint64_t arguments[AETHER_CDEV_SLOTS]) {
    if (operation == 0 || operation > AETHER_CDEV_OPERATION_MAX)
        return AETHER_INVALID;
    struct aether_cdev_control control = {.version = AETHER_CDEV_VERSION,
                                          .operation = operation,
                                          .status = status};
    if (arguments != NULL)
        for (unsigned int index = 0; index < AETHER_CDEV_SLOTS; ++index)
            control.arguments[index] = arguments[index];
    struct aether_message message = {.capability = capability,
                                     .length = capability != 0 ? length : 0,
                                     .cookie = cookie,
                                     .control_length = sizeof(control)};
    if (capability != 0) {
        message.rights = capability_rights(operation);
        if ((operation == AETHER_CDEV_MMAP &&
             control.arguments[AETHER_CDEV_MMAP_READONLY]) ||
            ((operation == AETHER_CDEV_FD_EXPORT ||
              operation == AETHER_CDEV_ANSWER) &&
             (control.arguments[2] == AETHER_CDEV_EXPORT_SYNC ||
              !(control.arguments[1] & AETHER_CDEV_RDWR))))
            message.rights &= ~(uint32_t)AETHER_RIGHT_WRITE;
    }
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(channel, &message);
}

int aether_cdev_decode(const struct aether_completion *completion,
                       struct aether_cdev_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AETHER_CDEV_VERSION)
        return AETHER_NOT_SUPPORTED;
    if (control->operation == 0 ||
        control->operation > AETHER_CDEV_OPERATION_MAX)
        return AETHER_INVALID;
    return AETHER_OK;
}
