#ifndef AETHER_NVIDIA_BUS_H
#define AETHER_NVIDIA_BUS_H

#include <aether/device.h>

struct nvidia_region {
    struct nvidia_region *next;
    struct aether_device_info info;
    aether_handle_t memory;
};

struct nvidia_mapping;

struct nvidia_bus {
    struct nvidia_bus *next;
    struct aether_device_info pci;
    aether_handle_t device;
    size_t page;
    struct nvidia_region *regions;
    struct nvidia_mapping *mappings;
};

int nvidia_bus_open(struct nvidia_bus *bus, aether_handle_t authority,
                    const struct aether_device_info *info);
void nvidia_bus_close(struct nvidia_bus *bus);
int nvidia_bus_map(struct nvidia_bus *bus, uint64_t physical, size_t length,
                   void **out);
int nvidia_bus_unmap(struct nvidia_bus *bus, void *address, size_t length);
int64_t nvidia_bus_dma_create(struct nvidia_bus *bus, size_t size,
                              bool contiguous, struct aether_device_info *pci);
/* A handle to a range of a BAR by physical address, mapped with `cache`. */
int nvidia_bus_slice(uint64_t physical, uint64_t length, uint32_t cache,
                     aether_handle_t *out);
bool nvidia_bus_dma_matches(struct nvidia_bus *bus,
                            const struct aether_device_info *pci);

#endif
