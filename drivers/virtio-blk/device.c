#include "blk.h"
#include "device.h"
#include <aether/umalloc.h>

static int submit(void *state, enum block_device_operation operation,
                  uint64_t sector, const void *data, uint32_t length,
                  void *context, block_device_complete complete) {
    uint32_t native;
    switch (operation) {
    case BLOCK_DEVICE_READ:
        native = VIRTIO_BLK_READ;
        break;
    case BLOCK_DEVICE_WRITE:
        native = VIRTIO_BLK_WRITE;
        break;
    case BLOCK_DEVICE_FLUSH:
        native = VIRTIO_BLK_FLUSH;
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    return virtio_blk_submit(state, native, sector, data, length, context,
                             complete);
}

static int poll(void *state) { return virtio_blk_poll(state); }
static bool busy(const void *state) { return virtio_blk_busy(state); }
static void stop(void *state) {
    virtio_blk_stop(state);
    ufree(state);
}
static const struct block_device_ops operations = {
    .submit = submit, .poll = poll, .busy = busy, .stop = stop};

int virtio_block_open(struct block_device *device, aether_handle_t authority,
                      const struct aether_device_info *info) {
    if (info->kind == AETHER_DEVICE_PCI_BAR &&
        !virtio_pci_matches(info, VIRTIO_BLK_DEVICE_ID))
        return AETHER_NOT_FOUND;
    if (info->kind != AETHER_DEVICE_PCI_BAR &&
        info->kind != AETHER_DEVICE_VIRTIO_MMIO)
        return AETHER_NOT_FOUND;
    struct virtio_blk *block = ucalloc(1, sizeof(*block));
    if (block == NULL)
        return AETHER_NO_MEMORY;
    int result = info->kind == AETHER_DEVICE_PCI_BAR
                     ? virtio_pci_open(&block->transport, authority, info)
                     : virtio_mmio_open(&block->transport, authority, info);
    if (result != AETHER_OK) {
        ufree(block);
        return result == AETHER_NOT_SUPPORTED ? AETHER_NOT_FOUND : result;
    }
    if (block->transport.device_id != VIRTIO_BLK_DEVICE_ID) {
        virtio_transport_release(&block->transport);
        ufree(block);
        return AETHER_NOT_FOUND;
    }
    result = virtio_blk_start(block);
    if (result != AETHER_OK) {
        stop(block);
        return result;
    }
    device->ops = &operations;
    device->state = block;
    device->info =
        (struct block_device_info){.sectors = block->sectors,
                                   .max_transfer = VIRTIO_BLK_TRANSFER,
                                   .readonly = block->readonly,
                                   .flush = block->flush};
    return AETHER_OK;
}
