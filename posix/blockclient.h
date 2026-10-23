#ifndef POSIX_BLOCKCLIENT_H
#define POSIX_BLOCKCLIENT_H

#include <aether/ipc.h>
#include <aether/ambus.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The block devices the server publishes as nodes, and the bytes behind them.
 */

/* Begin looking for a device the server has not found yet, and go on looking
 * for as long as the server runs: a driver that registers after the boot has to
 * be found too. */
int posix_blockclient_start(aether_handle_t bus);

/* Whether a request to the service is out and unanswered. Nothing that would
 * have to wait on this client can run until it is answered. */
bool posix_blockclient_pending(void);

/* Whether this client is in the middle of anything at all: a request out, or an
 * answer that has come back for a request whose turn has not reached it yet. */
bool posix_blockclient_busy(void);

/* Whether this device number names a device the client reached. */
bool posix_blockclient_owns(uint64_t device);
int posix_blockclient_filesystem(uint64_t device, char name[AMBUS_NAME_SIZE]);

/* Whether there is a queue for the answers to wait on. */
bool posix_blockclient_watching(void);

void posix_blockclient_observe(struct aether_queue_wait *wait);
bool posix_blockclient_poll(void);

/* Move `count` bytes between the caller's memory and the device, starting at
 * `position`. */
int posix_blockclient_transfer(uint64_t cookie, bool write, uint64_t device,
                               uint64_t position, aether_handle_t caller_memory,
                               uint64_t memory_offset, size_t count,
                               size_t *actual);

#endif
