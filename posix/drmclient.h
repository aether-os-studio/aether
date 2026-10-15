#ifndef POSIX_DRMCLIENT_H
#define POSIX_DRMCLIENT_H

#include <aether/display.h>
#include <aether/ipc.h>
#include <stdbool.h>

/* The card nodes the server publishes, and where they come from. */

/* Begin looking for a display the server has not found yet, and go on looking
 * for as long as the server runs. */
int posix_drmclient_start(aether_handle_t bus);

/* Whether the server has published a device with this device number. */
bool posix_drmclient_owns(uint64_t device);

/* Which card a node belongs to, by the minor of either of the card's names, or
 * -1 for a number this walk has not published. */
int posix_drmclient_card(uint32_t minor);

/* What the display behind a card said it is, by the minor of one of the card's
 * two names. */
bool posix_drmclient_identity(uint32_t minor,
                              struct aether_display_identity *identity);

/* Whether there is a queue for the answers to wait on, which there is not
 * until the first request has been made. */
bool posix_drmclient_watching(void);

void posix_drmclient_observe(struct aether_queue_wait *wait);
bool posix_drmclient_poll(void);

#endif
