#ifndef LCOMPAT_USB_H
#define LCOMPAT_USB_H

#include <aether/types.h>

struct lcompat_usb;
/* One running Linux library and one physical device per driver process.
 * The caller owns endpoint. Poll returns -ENODEV when it is unplugged. */
int lcompat_usb_attach(aether_handle_t endpoint, struct lcompat_usb **out);
int lcompat_usb_poll(struct lcompat_usb *bus);
void lcompat_usb_detach(struct lcompat_usb *bus);

#endif
