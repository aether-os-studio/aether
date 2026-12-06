#ifndef POSIX_EXEC_H
#define POSIX_EXEC_H

#include "state.h"
#include <aether/boot.h>

void posix_execution_init(const struct aether_bootstrap *bootstrap,
                          uint32_t page_size);
int posix_setup_queue(struct posix_process *process);
int posix_spawn_image(struct posix_process *parent, aether_handle_t memory,
                      const struct aether_completion *completion,
                      const struct aether_posix_control *control,
                      uint32_t *pid);
int posix_exec_begin(struct posix_process *process, aether_handle_t memory,
                     const struct aether_completion *completion);
void posix_exec_progress(struct posix_process *process);
void posix_exec_discard(struct posix_process *process);
int posix_clone_legacy_begin(struct posix_process *process, uint64_t entry,
                             uint64_t stack, uint64_t cookie);
int posix_clone_begin(struct posix_process *process, uint64_t entry,
                      uint64_t stack, aether_handle_t memory,
                      const struct aether_completion *completion,
                      uint64_t cookie);
void posix_clone_progress(struct posix_process *process);
int posix_clone_ready(struct posix_process *process, int64_t status);
void posix_clone_discard(struct posix_process *process);

static inline bool posix_cloning(const struct posix_process *process) {
    return process->cloning && !process->clone_ready;
}

#endif
