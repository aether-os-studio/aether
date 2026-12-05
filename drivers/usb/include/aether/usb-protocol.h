#ifndef AETHER_USB_PROTOCOL_H
#define AETHER_USB_PROTOCOL_H

#include <aether/ipc.h>
#include <aether/usb.h>

#define USB_PROTOCOL_VERSION 0x55530001U
#define USB_PROTOCOL_DEPTH 16U
/* Transfers a session may have in flight, each on its own endpoint. */
#define USB_SESSION_TRANSFERS 8U
#define USB_DEVICE_CLASS_MSC 8U

enum usb_operation {
    USB_CONNECT = 1,
    USB_BUFFER,
    USB_TRANSFER,
    USB_CANCEL,
    USB_CLEAR_HALT,
    USB_CONFIGURATION,
    USB_CLOSE,
    USB_DESCRIBE
};

struct usb_match_info {
    uint16_t vendor, product, revision;
    uint8_t device_class, device_subclass, device_protocol;
    uint8_t interface_class, interface_subclass, interface_protocol, number;
};

/* Setup fields are little endian bytes; all other fields use the native ABI. */
struct usb_control {
    uint32_t version, operation;
    int32_t status;
    uint32_t flags;
    uint64_t device, offset;
    uint32_t length, actual, timeout_ms;
    uint8_t endpoint, type;
    uint16_t reserved;
    union {
        struct {
            uint8_t setup[8];
            uint64_t value;
        };
        struct usb_match_info identity;
    };
};

_Static_assert(sizeof(struct usb_control) == AETHER_IPC_CONTROL_SIZE,
               "USB control ABI");

int usb_decode(const struct aether_completion *completion,
               struct usb_control *control);
int usb_send(aether_handle_t endpoint, const struct usb_control *control,
             aether_handle_t capability, uint32_t rights, uint64_t cookie);

#endif
