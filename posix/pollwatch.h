#ifndef POSIX_POLLWATCH_H
#define POSIX_POLLWATCH_H

#include "state.h"

/* The server's side of a watch.
 *
 * A watch is a set of descriptors the caller is watching, and the answer the
 * server keeps up to date for it. The set belongs to the caller: it writes it
 * into the area the two of them share, and the server reads it from there. The
 * answer belongs to the server: it writes the ready list into the same area,
 * and the caller reads it from there and waits on the word that moves when it
 * changes.
 *
 * The two of them therefore never have to speak to each other to wait. The
 * server learns that a descriptor has become ready from the network, and the
 * caller learns it from the word -- which is what makes a wait an event rather
 * than a question asked again and again. */

/* Make a watch and the area it is answered in. The area is the caller's to
 * write the set into and to read the answer from. */
int posix_poll_watch_create(struct posix_process *process,
                            struct aether_posix_control *control);

/* The set has changed: the caller has written a new one into the area. */
int posix_poll_watch_set(struct posix_process *process,
                         struct aether_posix_control *control);

/* The readiness of a state has moved. */
void posix_poll_watch_publish(struct posix_poll_state *state, uint32_t events);

/* A descriptor a watch is following is gone. */
void posix_poll_watch_forget(struct posix_process *process,
                             uint32_t descriptor);

/* The watches of a process are let go of when it ends. */
void posix_poll_watch_close(struct posix_process *process);

#endif
