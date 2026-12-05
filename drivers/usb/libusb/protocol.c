#include <aether/string.h>
#include <aether/usb-protocol.h>

int usb_decode(const struct aether_completion *completion,
               struct usb_control *control) {
    if (completion == NULL || control == NULL ||
        completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != USB_PROTOCOL_VERSION || control->reserved != 0)
        return AETHER_NOT_SUPPORTED;
    if (control->operation < USB_CONNECT || control->operation > USB_DESCRIBE ||
        (control->flags & ~USB_SHORT_OK) != 0)
        return AETHER_INVALID;
    return AETHER_OK;
}

int usb_send(aether_handle_t endpoint, const struct usb_control *control,
             aether_handle_t capability, uint32_t rights, uint64_t cookie) {
    if (control == NULL)
        return AETHER_INVALID;
    struct aether_message message = {.capability = capability,
                                     .cookie = cookie,
                                     .rights = rights,
                                     .control_length = sizeof(*control)};
    if (capability != 0 && control->operation == USB_BUFFER &&
        control->status == AETHER_OK)
        message.length = control->length;
    memcpy(message.control, control, sizeof(*control));
    return aether_channel_send(endpoint, &message);
}
