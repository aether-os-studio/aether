#include "bus.h"

#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <os-interface.h>

static struct ulock buses_lock = ULOCK_INITIALIZER;
static struct nvidia_bus *buses;

struct nvidia_mapping {
    struct nvidia_mapping *next;
    uintptr_t base, address;
    size_t size, length;
};

static bool same_function(const struct aether_device_info *a,
                          const struct aether_device_info *b) {
    return a->pci_segment == b->pci_segment && a->pci_bus == b->pci_bus &&
           a->pci_slot == b->pci_slot && a->pci_function == b->pci_function;
}

static int map_memory(const struct aether_device_info *info,
                      aether_handle_t memory, size_t page, uint64_t offset,
                      size_t length, uintptr_t *base, size_t *size,
                      uintptr_t *address) {
    size_t prefix = (size_t)(info->address & (page - 1U));
    if (offset > info->size || length > info->size - offset ||
        offset > SIZE_MAX - prefix)
        return AETHER_INVALID;
    size_t position = (size_t)offset + prefix;
    size_t extra = position & (page - 1U);
    if (length > SIZE_MAX - extra || length + extra > SIZE_MAX - (page - 1U))
        return AETHER_INVALID;
    size_t rounded = (length + extra + page - 1U) & ~(page - 1U);
    int64_t mapped = aether_map_any(0, memory, position - extra, rounded,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped < 0)
        return (int)mapped;
    *base = (uintptr_t)mapped;
    *size = rounded;
    *address = (uintptr_t)mapped + extra;
    return AETHER_OK;
}

void nvidia_bus_close(struct nvidia_bus *bus) {
    ulock_lock(&buses_lock);
    for (struct nvidia_bus **link = &buses; *link != NULL;
         link = &(*link)->next) {
        if (*link == bus) {
            *link = bus->next;
            break;
        }
    }
    while (bus->mappings != NULL) {
        struct nvidia_mapping *mapping = bus->mappings;
        bus->mappings = mapping->next;
        (void)aether_unmap(0, mapping->base, mapping->size);
        ufree(mapping);
    }
    while (bus->regions != NULL) {
        struct nvidia_region *region = bus->regions;
        bus->regions = region->next;
        (void)aether_destroy_handle(region->memory);
        ufree(region);
    }
    memset(bus, 0, sizeof(*bus));
    ulock_unlock(&buses_lock);
}

int nvidia_bus_open(struct nvidia_bus *bus, aether_handle_t authority,
                    const struct aether_device_info *info) {
    if (bus == NULL || info == NULL)
        return AETHER_INVALID;
    memset(bus, 0, sizeof(*bus));
    if (info->kind != AETHER_DEVICE_PCI_BAR || info->pci_vendor != 0x10deU ||
        info->pci_bar != 0 || info->resource != AETHER_DEVICE_RESOURCE_MMIO)
        return AETHER_NOT_FOUND;
    if (info->pci_slot >= 32 || info->pci_function >= 8)
        return AETHER_INVALID;
    struct aether_kernel_info kernel;
    int64_t copied =
        aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel));
    if (copied != sizeof(kernel))
        return copied < 0 ? (int)copied : AETHER_INVALID;
    bus->page = kernel.page_size;
    if (bus->page < sizeof(uint32_t) || (bus->page & (bus->page - 1U)) != 0)
        return AETHER_INVALID;
    bus->pci = *info;
    /* Not the card's audio, USB-C or UCSI function: those are other drivers',
     * and closing the last handle to a function stops it. */
    int64_t class_revision = aether_device_config(authority, info->index, 8, 4);
    if (class_revision < 0)
        return (int)class_revision;
    if ((uint64_t)class_revision >> 24 != 3)
        return AETHER_NOT_FOUND;
    int result;
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info candidate;
        copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &candidate,
                                        sizeof(candidate));
        if (copied == 0)
            break;
        if (copied != sizeof(candidate)) {
            result = copied < 0 ? (int)copied : AETHER_INVALID;
            goto failed;
        }
        if (candidate.kind != AETHER_DEVICE_PCI_BAR ||
            !same_function(info, &candidate))
            continue;
        struct nvidia_region *region = ucalloc(1, sizeof(*region));
        if (region == NULL) {
            result = AETHER_NO_MEMORY;
            goto failed;
        }
        int64_t memory = aether_device_open(authority, candidate.index);
        if (memory < 0) {
            ufree(region);
            result = (int)memory;
            goto failed;
        }
        region->info = candidate;
        region->memory = (aether_handle_t)memory;
        region->next = bus->regions;
        bus->regions = region;
        if (candidate.index == info->index)
            bus->device = region->memory;
    }
    if (bus->device == 0) {
        result = AETHER_NOT_FOUND;
        goto failed;
    }
    int64_t identity = aether_pci_read(bus->device, 0, 4);
    class_revision = aether_pci_read(bus->device, 8, 4);
    if (identity < 0 || class_revision < 0) {
        result = (int)(identity < 0 ? identity : class_revision);
        goto failed;
    }
    if ((uint64_t)identity !=
            ((uint32_t)info->pci_device << 16 | info->pci_vendor) ||
        (uint64_t)class_revision >> 24 != 3) {
        result = AETHER_NOT_FOUND;
        goto failed;
    }
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *other = buses; other != NULL; other = other->next) {
        if (same_function(&other->pci, info)) {
            ulock_unlock(&buses_lock);
            result = AETHER_BUSY;
            goto failed;
        }
    }
    bus->next = buses;
    buses = bus;
    ulock_unlock(&buses_lock);
    return AETHER_OK;
failed:
    nvidia_bus_close(bus);
    return result;
}

static int map_range(struct nvidia_bus *bus, uint64_t physical, size_t length,
                     void **out) {
    if (bus == NULL || bus->device == 0 || out == NULL || length == 0)
        return AETHER_INVALID;
    *out = NULL;
    for (struct nvidia_region *region = bus->regions; region != NULL;
         region = region->next) {
        if (region->info.resource != AETHER_DEVICE_RESOURCE_MMIO ||
            physical < region->info.address)
            continue;
        uint64_t offset = physical - region->info.address;
        if (offset > region->info.size || length > region->info.size - offset)
            continue;
        struct nvidia_mapping *mapping = ucalloc(1, sizeof(*mapping));
        if (mapping == NULL)
            return AETHER_NO_MEMORY;
        int result =
            map_memory(&region->info, region->memory, bus->page, offset, length,
                       &mapping->base, &mapping->size, &mapping->address);
        if (result != AETHER_OK) {
            ufree(mapping);
            return result;
        }
        mapping->length = length;
        mapping->next = bus->mappings;
        bus->mappings = mapping;
        *out = (void *)mapping->address;
        return AETHER_OK;
    }
    return AETHER_DENIED;
}

static int unmap_range(struct nvidia_bus *bus, void *address, size_t length) {
    if (bus == NULL)
        return AETHER_INVALID;
    struct nvidia_mapping **link = &bus->mappings;
    while (*link != NULL) {
        struct nvidia_mapping *mapping = *link;
        if (mapping->address == (uintptr_t)address &&
            mapping->length == length) {
            int result = aether_unmap(0, mapping->base, mapping->size);
            if (result != AETHER_OK)
                return result;
            *link = mapping->next;
            ufree(mapping);
            return AETHER_OK;
        }
        link = &mapping->next;
    }
    return AETHER_NOT_FOUND;
}

int nvidia_bus_map(struct nvidia_bus *bus, uint64_t physical, size_t length,
                   void **out) {
    ulock_lock(&buses_lock);
    int result = map_range(bus, physical, length, out);
    ulock_unlock(&buses_lock);
    return result;
}

int nvidia_bus_unmap(struct nvidia_bus *bus, void *address, size_t length) {
    ulock_lock(&buses_lock);
    int result = unmap_range(bus, address, length);
    ulock_unlock(&buses_lock);
    return result;
}

void *NV_API_CALL os_pci_init_handle(NvU32 domain, NvU8 number, NvU8 slot,
                                     NvU8 function, NvU16 *vendor,
                                     NvU16 *device) {
    if (vendor == NULL || device == NULL)
        return NULL;
    void *handle = NULL;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses; bus != NULL; bus = bus->next) {
        if (domain == bus->pci.pci_segment && number == bus->pci.pci_bus &&
            slot == bus->pci.pci_slot && function == bus->pci.pci_function) {
            *vendor = bus->pci.pci_vendor;
            *device = bus->pci.pci_device;
            handle = bus;
            break;
        }
    }
    ulock_unlock(&buses_lock);
    return handle;
}

static NV_STATUS configuration(void *handle, NvU32 offset, NvU32 width,
                               NvU32 *value, bool write) {
    if (value == NULL || offset > 0x1000U - width || offset % width != 0)
        return NV_ERR_INVALID_ARGUMENT;
    NV_STATUS result = NV_ERR_INVALID_ARGUMENT;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses; bus != NULL; bus = bus->next) {
        if (bus != handle)
            continue;
        int64_t access =
            write ? aether_pci_write(bus->device, offset, width, *value)
                  : aether_pci_read(bus->device, offset, width);
        if (access >= 0) {
            if (!write)
                *value = (NvU32)access;
            result = NV_OK;
        } else {
            result = NV_ERR_OPERATING_SYSTEM;
        }
        break;
    }
    ulock_unlock(&buses_lock);
    return result;
}

NV_STATUS NV_API_CALL os_pci_read_byte(void *handle, NvU32 offset, NvU8 *out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    NvU32 value;
    NV_STATUS result = configuration(handle, offset, 1, &value, false);
    if (result == NV_OK)
        *out = (NvU8)value;
    return result;
}

NV_STATUS NV_API_CALL os_pci_read_word(void *handle, NvU32 offset, NvU16 *out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    NvU32 value;
    NV_STATUS result = configuration(handle, offset, 2, &value, false);
    if (result == NV_OK)
        *out = (NvU16)value;
    return result;
}

NV_STATUS NV_API_CALL os_pci_read_dword(void *handle, NvU32 offset,
                                        NvU32 *out) {
    return configuration(handle, offset, 4, out, false);
}

NV_STATUS NV_API_CALL os_pci_write_byte(void *handle, NvU32 offset,
                                        NvU8 value) {
    NvU32 word = value;
    return configuration(handle, offset, 1, &word, true);
}

NV_STATUS NV_API_CALL os_pci_write_word(void *handle, NvU32 offset,
                                        NvU16 value) {
    NvU32 word = value;
    return configuration(handle, offset, 2, &word, true);
}

NV_STATUS NV_API_CALL os_pci_write_dword(void *handle, NvU32 offset,
                                         NvU32 value) {
    return configuration(handle, offset, 4, &value, true);
}

NvBool NV_API_CALL os_pci_remove_supported(void) { return NV_FALSE; }

void *NV_API_CALL os_map_kernel_space(NvU64 physical, NvU64 length,
                                      NvU32 cache) {
    if (length == 0 || length > SIZE_MAX ||
        (cache != NV_MEMORY_UNCACHED && cache != NV_MEMORY_UNCACHED_WEAK &&
         cache != NV_MEMORY_WRITECOMBINED && cache != NV_MEMORY_DEFAULT))
        return NULL;
    /* Native MMIO is uncached; write-combining requests use this stronger mode.
     */
    void *address = NULL;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses; bus != NULL; bus = bus->next) {
        int result = map_range(bus, physical, (size_t)length, &address);
        if (result != AETHER_DENIED)
            break;
    }
    ulock_unlock(&buses_lock);
    return address;
}

void NV_API_CALL os_unmap_kernel_space(void *address, NvU64 length) {
    if (length == 0 || length > SIZE_MAX)
        return;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses; bus != NULL; bus = bus->next) {
        if (unmap_range(bus, address, (size_t)length) != AETHER_NOT_FOUND)
            break;
    }
    ulock_unlock(&buses_lock);
}

int64_t nvidia_bus_dma_create(struct nvidia_bus *requested, size_t size,
                              bool contiguous, struct aether_device_info *pci) {
    int64_t result = AETHER_NOT_FOUND;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses; bus != NULL; bus = bus->next) {
        if (requested != NULL && bus != requested)
            continue;
        if ((bus->pci.flags & AETHER_DEVICE_DMA_COHERENT) == 0) {
            result = AETHER_NOT_SUPPORTED;
            if (requested != NULL)
                break;
            continue;
        }
        result = contiguous ? aether_dma_create(bus->device, size)
                            : aether_dma_create_runs(bus->device, size);
        if (result >= 0)
            *pci = bus->pci;
        break;
    }
    ulock_unlock(&buses_lock);
    return result;
}

bool nvidia_bus_dma_matches(struct nvidia_bus *requested,
                            const struct aether_device_info *pci) {
    bool matches = false;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses; bus != NULL; bus = bus->next) {
        if (bus == requested && same_function(&bus->pci, pci)) {
            matches = true;
            break;
        }
    }
    ulock_unlock(&buses_lock);
    return matches;
}

int nvidia_bus_slice(uint64_t physical, uint64_t length, uint32_t cache,
                     aether_handle_t *out) {
    int64_t result = AETHER_NOT_FOUND;
    ulock_lock(&buses_lock);
    for (struct nvidia_bus *bus = buses;
         bus != NULL && result == AETHER_NOT_FOUND; bus = bus->next) {
        for (struct nvidia_region *region = bus->regions; region != NULL;
             region = region->next) {
            const struct aether_device_info *info = &region->info;
            if (info->resource != AETHER_DEVICE_RESOURCE_MMIO ||
                physical < info->address ||
                physical - info->address > info->size ||
                length > info->size - (physical - info->address))
                continue;
            result = aether_device_slice(
                region->memory, physical - info->address, length,
                AETHER_PROT_READ | AETHER_PROT_WRITE, cache);
            break;
        }
    }
    ulock_unlock(&buses_lock);
    if (result < 0)
        return (int)result;
    *out = (aether_handle_t)result;
    return AETHER_OK;
}
