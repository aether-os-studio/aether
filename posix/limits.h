#ifndef POSIX_LIMITS_H
#define POSIX_LIMITS_H

#include "state.h"

/* What a process may use, per resource, by the numbering the C library gives a
 * program. */
void posix_rlimit_reset(struct posix_process *process);
void posix_rlimit_inherit(struct posix_process *child,
                          const struct posix_process *parent);
int posix_rlimit_get(struct posix_process *process,
                     struct aether_posix_control *control);
int posix_rlimit_set(struct posix_process *process,
                     struct aether_posix_control *control);
int posix_priority(struct posix_process *process,
                   struct aether_posix_control *control);

int posix_scheduler(struct posix_process *process,
                    struct aether_posix_control *control, uint64_t sender);

#endif
