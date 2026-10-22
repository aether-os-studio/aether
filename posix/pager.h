#ifndef POSIX_PAGER_H
#define POSIX_PAGER_H

#include "state.h"

/* A file's pages, read when they are faulted rather than all at once. */

/* Set the page size. I/O resources are allocated on the first file pager. */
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

/* Queue bounded advisory I/O without holding the requesting process. */
int posix_pager_readahead(struct posix_description *description,
                          uint64_t offset, uint64_t length);

/* Write a shared file mapping back to its filesystem. */
int posix_pager_sync(struct posix_process *process, uint32_t descriptor,
                     uint64_t offset, uint64_t length);

/* Keep inherited file pages available after the parent exits or execs. */
int posix_pager_inherit(struct posix_process *child,
                        struct posix_process *parent);

/* Let go of this process's file pagers on exit or successful exec. */
void posix_pager_release(struct posix_process *process);

#endif
