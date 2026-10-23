#include "xhci.h"
#include <aether/info.h>
#include <aether/syscall.h>

static int match_class(aether_handle_t authority,
                       const struct aether_device_info *info) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info host;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &host, sizeof(host));
        if (copied == 0)
            return AETHER_NOT_FOUND;
        if (copied != sizeof(host))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        if (host.kind != AETHER_DEVICE_PCI_HOST ||
            host.pci_segment != info->pci_segment)
            continue;
        if (info->pci_bus < host.pci_bus)
            return AETHER_INVALID;
        uint64_t slot = (uint64_t)(info->pci_bus - host.pci_bus) * 0x100000U +
                        (uint64_t)info->pci_slot * 0x8000U +
                        (uint64_t)info->pci_function * 0x1000U;
        if (slot > host.size || host.size - slot < 4096 ||
            (host.address & 4095U) != 0)
            return AETHER_INVALID;
        int64_t handle = aether_device_open(authority, host.index);
        if (handle < 0)
            return (int)handle;
        int64_t mapping = aether_map_any(0, (aether_handle_t)handle, slot, 4096,
                                         AETHER_PROT_READ);
        int result = mapping < 0 ? (int)mapping : AETHER_NOT_FOUND;
        if (mapping >= 0) {
            volatile uint32_t *config = (void *)(uintptr_t)mapping;
            uint32_t identity = config[0];
            uint32_t class_revision = config[2];
            aether_io_barrier();
            if (identity ==
                    ((uint32_t)info->pci_device << 16 | info->pci_vendor) &&
                class_revision >> 8 == 0x0c0330U)
                result = AETHER_OK;
            (void)aether_unmap(0, (uint64_t)mapping, 4096);
        }
        (void)aether_destroy_handle((aether_handle_t)handle);
        return result;
    }
}

int xhci_pci_open(struct xhci *xhci, aether_handle_t authority,
                  const struct aether_device_info *info) {
    if (info == NULL || info->kind != AETHER_DEVICE_PCI_BAR ||
        info->pci_bar != 0 || info->resource != AETHER_DEVICE_RESOURCE_MMIO)
        return AETHER_NOT_FOUND;
    int result = match_class(authority, info);
    if (result != AETHER_OK)
        return result;
    size_t prefix = (size_t)(info->address & 4095U);
    if (info->size < 0x1000 || info->size > UINT32_MAX ||
        info->size > SIZE_MAX - prefix - 4095U)
        return AETHER_INVALID;
    int64_t handle = aether_device_open(authority, info->index);
    if (handle < 0)
        return (int)handle;
    xhci->host.device = (aether_handle_t)handle;
    xhci->host.coherent = (info->flags & AETHER_DEVICE_DMA_COHERENT) != 0;
    xhci->host.state = xhci;
    size_t size = ((size_t)info->size + prefix + 4095U) & ~(size_t)4095U;
    int64_t mapping = aether_map_any(0, (aether_handle_t)handle, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        xhci->host.device = 0;
        return (int)mapping;
    }
    xhci->mapping = (uintptr_t)mapping;
    xhci->mapping_size = size;
    xhci->register_size = (size_t)info->size;
    xhci->registers = (volatile uint8_t *)((uintptr_t)mapping + prefix);
    return AETHER_OK;
}
