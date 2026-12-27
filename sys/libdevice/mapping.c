#include <aether/ddi.h>
#include <aether/syscall.h>

/* Device capabilities refer to the complete, page-aligned backing region.
 * Only the interval beginning at registers belongs to this device. */
int ddi_map_region(aether_handle_t parent,
                   const struct aether_device_info *info, uint32_t protections,
                   struct ddi_mapping *out) {
    if (!info || !out || !info->size ||
        info->resource != AETHER_DEVICE_RESOURCE_MMIO ||
        (protections & ~(uint32_t)(AETHER_PROT_READ | AETHER_PROT_WRITE)))
        return AETHER_INVALID;
    const size_t mask = AETHER_PAGE_SIZE - 1;
    size_t prefix = (size_t)(info->address & mask);
    if (info->size > SIZE_MAX - prefix - mask)
        return AETHER_LIMIT;
    size_t size = (prefix + (size_t)info->size + mask) & ~mask;
    int64_t device = ddi_open(parent, info->index);
    if (device < 0)
        return (int)device;
    int64_t mapping =
        aether_map_any(0, (aether_handle_t)device, 0, size, protections);
    if (mapping < 0) {
        (void)aether_destroy_handle((aether_handle_t)device);
        return (int)mapping;
    }
    *out = (struct ddi_mapping){.device = (aether_handle_t)device,
                                .address = (uintptr_t)mapping,
                                .mapped = size,
                                .registers = (uintptr_t)mapping + prefix,
                                .size = (size_t)info->size};
    return AETHER_OK;
}

void ddi_unmap_region(struct ddi_mapping *region) {
    if (region->mapped)
        (void)aether_unmap(0, region->address, region->mapped);
    if (region->device)
        (void)aether_destroy_handle(region->device);
    *region = (struct ddi_mapping){0};
}
