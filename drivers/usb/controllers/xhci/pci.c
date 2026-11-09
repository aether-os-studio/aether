#include "xhci.h"
#include <aether/info.h>
#include <aether/syscall.h>

/* Identity and class come from the function's config space. */
static int match_class(aether_handle_t authority,
                       const struct aether_device_info *info) {
    int64_t identity = aether_device_config(authority, info->index, 0, 4);
    int64_t class_revision = aether_device_config(authority, info->index, 8, 4);
    if (identity < 0)
        return (int)identity;
    if (class_revision < 0)
        return (int)class_revision;
    if ((uint32_t)identity !=
            ((uint32_t)info->pci_device << 16 | info->pci_vendor) ||
        (uint32_t)class_revision >> 8 != 0x0c0330U)
        return AETHER_NOT_FOUND;
    return AETHER_OK;
}

/* Intel 7- to 9-series PCHs boot with USB 2 routed to EHCI and SuperSpeed
 * off. There is no EHCI driver: take every port the masks allow, as Linux does.
 */
static void route_intel_ports(aether_handle_t device,
                              const struct aether_device_info *info) {
    uint16_t id = info->pci_device;
    if (info->pci_vendor != 0x8086U ||
        (id != 0x1e31U && id != 0x8c31U && id != 0x9c31U && id != 0x8cb1U &&
         id != 0x9cb1U))
        return;
    int64_t mask = aether_pci_read(device, 0xdc, 4);
    if (mask >= 0)
        (void)aether_pci_write(device, 0xd8, 4, (uint32_t)mask);
    mask = aether_pci_read(device, 0xd4, 4);
    if (mask >= 0)
        (void)aether_pci_write(device, 0xd0, 4, (uint32_t)mask);
}

int xhci_pci_open(struct xhci *xhci, aether_handle_t authority,
                  const struct aether_device_info *info) {
    if (info == NULL || info->kind != AETHER_DEVICE_PCI_BAR ||
        info->pci_bar != 0 || info->resource != AETHER_DEVICE_RESOURCE_MMIO)
        return AETHER_NOT_FOUND;
    size_t prefix = (size_t)(info->address & 4095U);
    if (info->size < 0x1000 || info->size > UINT32_MAX ||
        info->size > SIZE_MAX - prefix - 4095U)
        return AETHER_INVALID;
    int result = match_class(authority, info);
    if (result != AETHER_OK)
        return result;
    int64_t handle = aether_device_open(authority, info->index);
    if (handle < 0)
        return (int)handle;
    xhci->host.device = (aether_handle_t)handle;
    route_intel_ports(xhci->host.device, info);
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
