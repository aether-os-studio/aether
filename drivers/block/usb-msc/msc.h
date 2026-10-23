#ifndef AETHER_USB_MSC_H
#define AETHER_USB_MSC_H

#include <block/blockserver/device.h>

int usb_msc_open(struct block_device *device, aether_handle_t endpoint);

#endif
