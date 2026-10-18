#ifndef POSIX_FLOCK_H
#define POSIX_FLOCK_H

#include "state.h"

/* A lock on a file, held by an open file description and given up with it. */
int posix_flock(struct posix_process *process, uint32_t descriptor,
                uint64_t operation);
/* Give up every lock a description holds. */
void posix_flock_forget(struct posix_description *description);

int posix_record_lock(struct posix_process *process,
                      struct aether_posix_control *control);
/* NULL releases OFD locks at final close; otherwise release process locks. */
void posix_record_forget(struct posix_process *process,
                         const struct posix_description *description);

#endif
