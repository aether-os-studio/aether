#ifndef POSIX_USBCLIENT_H
#define POSIX_USBCLIENT_H

#include <aether/ambus.h>
#include <aether/ipc.h>
#include <stdbool.h>

#define POSIX_USB_ALIAS_SIZE 80U

struct posix_usb_match {
    char name[AMBUS_NAME_SIZE];
    char alias[POSIX_USB_ALIAS_SIZE];
};

/* Return the number of interfaces available in this snapshot. */
size_t posix_usbclient_matches(struct posix_usb_match *matches, size_t room);

bool posix_usbclient_poll(aether_handle_t bus, uint64_t now);
bool posix_usbclient_observe(struct aether_queue_wait *wait);

#endif
