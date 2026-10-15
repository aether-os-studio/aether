#ifndef POSIX_CONTROL_H
#define POSIX_CONTROL_H

#include "state.h"

int posix_control_init(void);
int posix_control_open(struct posix_process *process);
void posix_control_close(struct posix_process *process);
void posix_control_observe(struct aether_queue_wait *wait);
bool posix_control_poll(bool (*post)(struct posix_process *, uintptr_t));
void posix_control_run(uintptr_t argument);
int64_t posix_control_channel(uint64_t *tag);

#endif
