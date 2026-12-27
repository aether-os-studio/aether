#include <aether/ddi.h>
#include <aether/device.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/usb.h>

int usb_dma_create(struct usb_host *host, size_t size, struct usb_dma *buffer) {
    if (host == NULL || buffer == NULL || size == 0 || size > USB_MAX_TRANSFER)
        return AETHER_INVALID;
    *buffer = (struct usb_dma){0};
    size = (size + 4095U) & ~(size_t)4095U;
    int64_t handle = ddi_dma_create(host->device, size);
    if (handle < 0)
        return (int)handle;
    buffer->memory = (aether_handle_t)handle;
    struct aether_dma_info info;
    int result = aether_dma_info(buffer->memory, &info);
    if (result != AETHER_OK)
        goto fail;
    if (info.address > UINT64_MAX - (size - 1U) ||
        (host->dma_limit != 0 && info.address + size - 1U > host->dma_limit)) {
        result = AETHER_NOT_SUPPORTED;
        goto fail;
    }
    int64_t mapping = aether_map_any(0, buffer->memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        result = (int)mapping;
        goto fail;
    }
    buffer->mapping = (uintptr_t)mapping;
    buffer->address = info.address;
    buffer->size = size;
    memset((void *)buffer->mapping, 0, size);
    return AETHER_OK;
fail:
    usb_dma_destroy(buffer);
    return result;
}

int usb_dma_sync(struct usb_host *host, struct usb_dma *buffer, size_t offset,
                 size_t length, uint32_t direction) {
    if (buffer == NULL || offset > buffer->size ||
        length > buffer->size - offset)
        return AETHER_INVALID;
    return host->coherent
               ? AETHER_OK
               : aether_dma_sync(buffer->memory, offset, length, direction);
}

void usb_dma_destroy(struct usb_dma *buffer) {
    if (buffer->mapping != 0)
        (void)aether_unmap(0, buffer->mapping, buffer->size);
    if (buffer->memory != 0)
        (void)aether_destroy_handle(buffer->memory);
    *buffer = (struct usb_dma){0};
}
