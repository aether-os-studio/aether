#ifndef POSIX_VT_H
#define POSIX_VT_H

#include "state.h"

void posix_vt_init(struct posix_terminal *backend);
uint32_t posix_vt_active(void);
struct posix_terminal *posix_vt_terminal(uint32_t number);
int posix_vt_request(struct posix_process *process,
                     struct aether_posix_control *control, uint32_t *wait_for);
void posix_vt_exit(struct posix_process *process);

#endif
