#ifndef POSIX_MEMFD_H
#define POSIX_MEMFD_H

#include "state.h"

/* The page size of the machine, which is what a memfd's capacity is a whole
 * number of. */
void posix_memfd_init(uint32_t page);

/* A descriptor that stands for a memory object rather than for a file. */
int posix_memfd_create(struct posix_process *process,
                       struct aether_posix_control *control,
                       aether_handle_t memory,
                       const struct aether_completion *completion);
/* A file made over memory the caller already holds, rather than over memory
 * this server makes: `MEMFD_CREATE` with the capability's two roles swapped. */
int posix_memfd_adopt(struct posix_process *process,
                      struct aether_posix_control *control,
                      aether_handle_t memory,
                      const struct aether_completion *completion);
/* The three questions a descriptor that is a memfd is asked: for the memory
 * object it stands for, and for the seals on it. */
int posix_memfd_request(struct posix_process *process,
                        struct aether_posix_control *control);
int posix_sync_memory(struct posix_process *process,
                      struct aether_posix_control *control, bool poll);
/* The three ways a memfd behaves like a file. */
int posix_memfd_truncate(struct posix_description *description,
                         uint64_t length);
int posix_memfd_read(struct posix_description *description, uint64_t position,
                     uint8_t *destination, size_t count, size_t *actual);
int posix_memfd_write(struct posix_description *description, uint64_t position,
                      const uint8_t *source, size_t count, size_t *actual);

#endif
