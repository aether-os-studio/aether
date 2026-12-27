#include "device.h"
#include "cache.h"
#include <aether/string.h>
#include <aether/umalloc.h>
#include <block/virtio-blk/device.h>

struct block_pending {
    struct block_pending *next;
    enum block_device_operation operation;
    uint64_t sector;
    const void *data;
    uint32_t length;
    void *context;
    block_device_complete complete;
};

int block_device_ready(const struct block_device *device) {
    if (device == NULL || device->ops == NULL || device->failed)
        return AETHER_CLOSED;
    return device->ops->ready == NULL ? AETHER_OK
                                      : device->ops->ready(device->state);
}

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
    if (device->pending == NULL) {
        int result = block_cache_submit(device, operation, sector, data, length,
                                        context, complete);
        if (result != AETHER_BUSY)
            return result;
    }
    struct block_pending *pending = umalloc(sizeof(*pending));
    if (pending == NULL)
        return AETHER_NO_MEMORY;
    *pending = (struct block_pending){.operation = operation,
                                      .sector = sector,
                                      .data = data,
                                      .length = length,
                                      .context = context,
                                      .complete = complete};
    if (device->pending_tail != NULL)
        device->pending_tail->next = pending;
    else
        device->pending = pending;
    device->pending_tail = pending;
    return AETHER_OK;
}

int block_device_poll(struct block_device *device) {
    if (device == NULL || device->ops == NULL || device->failed)
        return AETHER_CLOSED;
    int result = device->ops->poll(device->state);
    if (result != AETHER_OK)
        device->failed = true;
    block_cache_poll(device);
    while (!device->failed && device->pending != NULL) {
        struct block_pending *pending = device->pending;
        int submitted = block_cache_submit(
            device, pending->operation, pending->sector, pending->data,
            pending->length, pending->context, pending->complete);
        if (submitted == AETHER_BUSY)
            break;
        device->pending = pending->next;
        if (device->pending == NULL)
            device->pending_tail = NULL;
        if (submitted != AETHER_OK)
            pending->complete(pending->context, submitted, NULL, 0);
        ufree(pending);
    }
    return result;
}

bool block_device_busy(const struct block_device *device) {
    return device != NULL && device->ops != NULL && !device->failed &&
           (device->pending != NULL || block_cache_busy(device) ||
            device->ops->busy(device->state));
}

void block_device_stop(struct block_device *device) {
    if (device != NULL && device->ops != NULL) {
        device->failed = true;
        device->ops->stop(device->state);
        while (device->pending != NULL) {
            struct block_pending *pending = device->pending;
            device->pending = pending->next;
            pending->complete(pending->context, AETHER_CLOSED, NULL, 0);
            ufree(pending);
        }
        block_cache_destroy(device);
        memset(device, 0, sizeof(*device));
    }
}
