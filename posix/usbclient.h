#ifndef POSIX_USBCLIENT_H
#define POSIX_USBCLIENT_H

#include <aether/ipc.h>
#include <stdbool.h>

bool posix_usbclient_poll(aether_handle_t bus, uint64_t now);
bool posix_usbclient_observe(struct aether_queue_wait *wait);

#endif
