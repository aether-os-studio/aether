#ifndef AETHER_USB_RNDIS_H
#define AETHER_USB_RNDIS_H

#include <net/netserver/device.h>

/* Claim the USB device behind endpoint if it speaks RNDIS. The device is
 * brought up asynchronously: its ready operation stays AETHER_BUSY until then.
 */
int usb_rndis_open(struct net_device *device, aether_handle_t endpoint);

#endif
