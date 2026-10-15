#ifndef POSIX_PAGER_H
#define POSIX_PAGER_H

#include "state.h"

/* A file's pages, read when they are faulted rather than all at once. */

/* Start the pager: its queue, its channel and the buffer a page is read into.
 * The page size is the one the whole server uses. */
int posix_pager_init(uint32_t page);

/* Take every demand that has arrived, and go on with what could not be answered
 * last turn. */
bool posix_pager_serve(void);

/* Name the demand queue in the wait the server sleeps on, so that a fault is
 * served when it happens and not at the next turn of the clock. */
void posix_pager_observe(struct aether_queue_wait *wait);

/* `AETHER_POSIX_MAP_FILE`: make a memory object whose pages come from the
 * file this process's descriptor names, and hand it to the caller. */
int posix_map_file(struct posix_process *process,
                   struct aether_posix_control *control);

/* Write a shared file mapping back to its filesystem. */
int posix_pager_sync(struct posix_process *process, uint32_t descriptor,
                     uint64_t offset, uint64_t length);

/* Keep inherited file pages available after the parent exits or execs. */
int posix_pager_inherit(struct posix_process *child,
                        struct posix_process *parent);

/* Let go of this process's interest in its file pagers, when it ends. */
void posix_pager_release(struct posix_process *process);

#endif
