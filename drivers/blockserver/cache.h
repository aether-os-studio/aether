#ifndef AETHER_BLOCK_CACHE_H
#define AETHER_BLOCK_CACHE_H

#include "device.h"

/* A memory budget, not a limit on disk size or number of filesystem nodes.
 * Entries and pending completions are allocated only when needed. */
#define BLOCK_CACHE_DEFAULT_BYTES (256U * 1024U * 1024U)
#define BLOCK_CACHE_BLOCK_SIZE 4096U

int block_cache_submit(struct block_device *device,
                       enum block_device_operation operation, uint64_t sector,
                       const void *data, uint32_t length, void *context,
                       block_device_complete complete);
void block_cache_poll(struct block_device *device);
bool block_cache_busy(const struct block_device *device);
void block_cache_destroy(struct block_device *device);

#endif
