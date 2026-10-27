#ifndef AETHER_BLOCK_DEVICE_H
#define AETHER_BLOCK_DEVICE_H

#include <aether/syscall.h>
#include <aether/device.h>
#include <stdbool.h>

enum block_device_operation {
    BLOCK_DEVICE_READ,
    BLOCK_DEVICE_WRITE,
    BLOCK_DEVICE_FLUSH
};

struct block_device_info {
    uint64_t sectors; /* 512-byte protocol sectors, independent of hardware. */
    uint32_t max_transfer;
    bool readonly, flush;
    bool stable;
    uint8_t identifier[16];
    uint32_t partition; /* 1-based for a partition, 0 for a whole disk. */
};

/* Completion data contains the transferred bytes until the callback returns. */
typedef void (*block_device_complete)(void *context, int result, void *data,
                                      uint32_t length);
struct block_device_ops {
    int (*ready)(const void *state);
    int (*submit)(void *state, enum block_device_operation operation,
                  uint64_t sector, const void *data, uint32_t length,
                  void *context, block_device_complete complete);
    int (*poll)(void *state);
    bool (*busy)(const void *state);
    void (*stop)(void *state);
};

struct block_device {
    const struct block_device_ops *ops;
    void *state;
    struct block_device_info info;
    bool failed;
    struct block_pending *pending, *pending_tail;
    struct block_cache *cache;
    size_t cache_limit;
};

int block_device_open(struct block_device *device, aether_handle_t authority,
                      const struct aether_device_info *info);
int block_device_submit(struct block_device *device,
                        enum block_device_operation operation, uint64_t sector,
                        const void *data, uint32_t length, void *context,
                        block_device_complete complete);
int block_device_poll(struct block_device *device);
bool block_device_busy(const struct block_device *device);
void block_device_stop(struct block_device *device);
struct block_identity {
    struct block_device *device;
    bool pending, done;
    int result;
};
int block_device_identify(struct block_identity *identity,
                          struct block_device *device);
int block_device_ready(const struct block_device *device);
void block_device_identifier(struct block_device *device, const char *scope,
                             const void *data, size_t length);

#endif
