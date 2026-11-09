#ifndef AETHER_NVIDIA_MEMORY_H
#define AETHER_NVIDIA_MEMORY_H

#include "bus.h"
#include <nvtypes.h>

struct nv_dma_device {
    struct nvidia_bus *bus;
    uint64_t mask;
};

/* A handle to pages of an RM sysmem allocation, for a client to map. */
int nvidia_memory_slice(void *private, uint64_t page_index, uint64_t length,
                        aether_handle_t *out);

/* A handle to the longest run of `pages` (addresses from KAPI) that one
 * allocation holds in order; `taken` says how many pages it covers. */
int nvidia_memory_slice_pages(const NvU64 *pages, size_t count, size_t *taken,
                              aether_handle_t *out);

#endif
