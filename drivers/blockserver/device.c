#include "device.h"
#include "cache.h"
#include <aether/string.h>
#include <virtio-blk/device.h>

int block_device_open(struct block_device *device, aether_handle_t authority,
                      const struct aether_device_info *info) {
    if (device == NULL || info == NULL)
        return AETHER_INVALID;
    memset(device, 0, sizeof(*device));
    device->cache_limit = BLOCK_CACHE_DEFAULT_BYTES;
    struct aether_kernel_info memory;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &memory, sizeof(memory)) ==
        sizeof(memory)) {
        uint64_t budget = memory.total_pages * memory.page_size / 32;
        if (budget < device->cache_limit)
            device->cache_limit = (size_t)budget;
    }
    typedef int (*backend_open)(struct block_device *, aether_handle_t,
                                const struct aether_device_info *);
    static const backend_open backends[] = {virtio_block_open};
    for (size_t index = 0; index < sizeof(backends) / sizeof(backends[0]);
         ++index) {
        int result = backends[index](device, authority, info);
        if (result != AETHER_NOT_FOUND)
            return result;
    }
    return AETHER_NOT_FOUND;
}

int block_device_submit(struct block_device *device,
                        enum block_device_operation operation, uint64_t sector,
                        const void *data, uint32_t length, void *context,
                        block_device_complete complete) {
    if (device == NULL || device->ops == NULL || device->failed)
        return AETHER_CLOSED;
    if (complete == NULL || operation > BLOCK_DEVICE_FLUSH)
        return AETHER_INVALID;
    if (operation != BLOCK_DEVICE_FLUSH &&
        (length == 0 || length % 512U != 0 ||
         length > device->info.max_transfer || sector >= device->info.sectors ||
         length / 512U > device->info.sectors - sector ||
         (operation == BLOCK_DEVICE_WRITE && data == NULL)))
        return AETHER_INVALID;
    return block_cache_submit(device, operation, sector, data, length, context,
                              complete);
}

int block_device_poll(struct block_device *device) {
    if (device == NULL || device->ops == NULL || device->failed)
        return AETHER_CLOSED;
    int result = device->ops->poll(device->state);
    if (result != AETHER_OK)
        device->failed = true;
    block_cache_poll(device);
    return result;
}

bool block_device_busy(const struct block_device *device) {
    return device != NULL && device->ops != NULL && !device->failed &&
           (block_cache_busy(device) || device->ops->busy(device->state));
}

void block_device_stop(struct block_device *device) {
    if (device != NULL && device->ops != NULL) {
        device->failed = true;
        device->ops->stop(device->state);
        block_cache_destroy(device);
        memset(device, 0, sizeof(*device));
    }
}
