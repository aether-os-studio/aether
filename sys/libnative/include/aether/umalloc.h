#ifndef AETHER_UMALLOC_H
#define AETHER_UMALLOC_H

#include <stddef.h>

/* Memory a component asks the kernel for as it runs. */

/* Room for `size` bytes, or NULL when the kernel would not give more memory. */
void *umalloc(size_t size);
void *umemalign(size_t alignment, size_t size);

/* The same, zeroed. `count * size` that does not fit in a size_t is refused
 * rather than wrapped into a smaller request. */
void *ucalloc(size_t count, size_t size);

/* `pointer` with its contents kept, in room for `size` bytes, or NULL when the
 * kernel would not give more memory -- in which case the block the caller
 * passed is untouched and still its own. */
void *urealloc(void *pointer, size_t size);

/* Give a block back. A null pointer is not a block and is not an error. */
void ufree(void *pointer);

/* How much memory has been asked of the kernel so far, and how much of that is
 * handed out. */
struct umalloc_stats {
    size_t mapped;
    size_t in_use;
    size_t blocks;
};
void umalloc_stats(struct umalloc_stats *stats);

#endif
