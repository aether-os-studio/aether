#ifndef POSIX_CDEVCLIENT_H
#define POSIX_CDEVCLIENT_H

#include <aether/ipc.h>
#include <stdbool.h>

/* The nodes of drivers registered as `cdev/<major>`, published in devtmpfs.
 * Programs open them here and then talk to the driver directly. */

int posix_cdevclient_start(aether_handle_t bus, uint32_t page);
bool posix_cdevclient_owns(uint64_t device);
bool posix_cdevclient_watching(void);
void posix_cdevclient_observe(struct aether_queue_wait *wait);
bool posix_cdevclient_poll(void);

#endif
