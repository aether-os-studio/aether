/* The card node, which is the one device this port answers itself.

   A DRM request names the caller's own memory -- the arrays a resources query
   is filled into, the strings a version query writes -- so a server cannot
   carry one and the answer has to be made in this address space. The library
   that makes it is `drivers/libdrmdrv`, built into libc so that every program
   has it; this is the port's end of the arrangement, and `aether-card.c` says
   what each of these is for. */

#ifndef AETHER_CARD_H
#define AETHER_CARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Whether this descriptor is a card the program has already asked something
   of. A lookup in the library's own table, and false until the first request,
   which is why it is not the whole of the test -- see `__aether_card_number`.
 */
bool __aether_card_known(int descriptor);

/* The card behind a descriptor, read from the descriptor's device number. It
   is the minor, because that is what the display service is found by, and the
   library turns a render node's minor back into the card it belongs to. False
   for a descriptor that is not a DRM node. */
bool __aether_card_number(int descriptor, uint32_t *number);

/* One request, answered in place. `number` is read only for a card the library
   has not met, so a known one is asked with zero. Answers an errno. */
int __aether_card_ioctl(int descriptor, uint32_t number, unsigned long request,
                        void *argument);

/* A read of a card, which is the flips it has finished. False when the
   descriptor is not a card. */
bool __aether_card_read(int descriptor, void *buffer, size_t size,
                        ssize_t *actual, int *error);

/* Whether a card has something to report, which is what a compositor's event
   loop is asking when it waits on one. */
bool __aether_card_poll(int descriptor, int writing, int *ready);

/* A descriptor going, and a second name for one arriving. Both are told to the
   library so that the connection outlives neither the last name nor a copy it
   has not been told about. */
void __aether_card_close(int descriptor);
void __aether_card_dup(int descriptor, int copy);

/* A window onto a card's buffer, which is the address the buffer already has
   rather than anything this program maps. False when the descriptor is not a
   card; an errno when it is one and the window is not its. */
bool __aether_card_map(int descriptor, uint64_t offset, size_t size,
                       void **window, int *error);

/* And the answer to taking such a window away, which is that there is nothing
   to do: the memory is the buffer's and goes when the buffer does. */
bool __aether_card_mapped(uintptr_t address, size_t size);

#endif
