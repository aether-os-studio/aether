#ifndef POSIX_INPUTCLIENT_H
#define POSIX_INPUTCLIENT_H

#include <aether/input.h>
#include <aether/ipc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The server's side of the input service. */

/* Find the input devices and publish them. */
int posix_inputclient_start(aether_handle_t endpoint, uint32_t page);

/* Whether `device` is a node this client published, which is what the file code
 * asks before it hands a read to it -- a device the server does not own and
 * does not recognise is one nothing can open. */
bool posix_inputclient_owns(uint64_t device);

/* Where a reader that has read nothing is: it is owed what happens from here
 * rather than the history of a device that has been running all boot. */
#define POSIX_INPUT_POSITION_NEW (~(uint64_t)0)

/* Not an event type: asks posix_inputclient_bits for the property bits. */
#define POSIX_INPUT_PROPERTIES 0xffU

/* Where a reader that is opening `device` starts, written through `position`:
 * the here and now, so that what it is owed is what happens from here. */
bool posix_inputclient_position(uint64_t device, uint64_t *position);

/* Whether this reader has events waiting, for a program that asked whether it
 * could read rather than reading. */
bool posix_inputclient_ready(uint64_t device, uint64_t position, int *ready);

/* One of evdev's own requests, answered out of the description the driver gave.
 */
int posix_inputclient_ioctl(uint64_t device, uint64_t request, uint8_t *answer,
                            size_t room, size_t *actual);

/* The codes a device was described as having of one kind, as the driver gave
 * them: the words of a bitmap and how many, or NULL for a number that is not a
 * kind with a bitmap or a device this client did not publish. */
const uint32_t *posix_inputclient_bits(uint64_t device, uint32_t type,
                                       size_t *words);

/* Whether `device` is one this client is waiting on -- a read of it is out, or
 * one was told there was nothing and is asked again on a clock. */
bool posix_inputclient_pending(uint64_t device);

/* Whether there is anything to wait on, and what. */
bool posix_inputclient_watching(void);
void posix_inputclient_observe(struct aether_queue_wait *wait);

/* Run whatever the last answer made possible. True when something happened. */
bool posix_inputclient_poll(void);

/* One read of one device, as it arrives from a program reading its node. */
int posix_inputclient_read(uint64_t device, bool wait, uint64_t *position,
                           uint8_t *bytes, size_t count, size_t *actual);

#endif
