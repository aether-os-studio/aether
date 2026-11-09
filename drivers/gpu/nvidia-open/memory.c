#include "memory.h"

#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <aether/umalloc.h>
#include <nv.h>
#include <os-interface.h>

#define CACHE_LINE 64U

struct cpu_mapping {
    struct cpu_mapping *next;
    uintptr_t base;
    size_t size;
    void *address;
    /* Set when the pages are not mapped cached; lives as long as the mapping.
     */
    aether_handle_t slice;
};

struct allocation {
    struct ulock lock;
    aether_handle_t memory;
    struct aether_device_info pci;
    size_t page, size, dma_mappings;
    NvU32 pages, cache;
    NvBool contiguous;
    struct cpu_mapping *mappings;
    /* CPU physical address of each page, or of the first when contiguous. */
    NvU64 *physical;
    struct allocation *next, *previous;
};

/* Every live allocation, so DRM can find the pages KAPI names. */
static struct ulock allocations_lock = ULOCK_INITIALIZER;
static struct allocation *allocations;

struct dma_mapping {
    struct allocation *allocation;
    struct nv_dma_device *device;
};

static NV_STATUS native_error(int64_t error) {
    if (error == AETHER_NO_MEMORY || error == AETHER_LIMIT)
        return NV_ERR_NO_MEMORY;
    return error == AETHER_NOT_SUPPORTED ? NV_ERR_NOT_SUPPORTED
                                         : NV_ERR_OPERATING_SYSTEM;
}

NV_STATUS NV_API_CALL os_alloc_mem(void **out, NvU64 size) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    if (size == 0 || size > SIZE_MAX)
        return NV_ERR_INVALID_ARGUMENT;
    *out = umalloc((size_t)size);
    return *out != NULL ? NV_OK : NV_ERR_NO_MEMORY;
}

void NV_API_CALL os_free_mem(void *memory) { ufree(memory); }

static bool cpu_cached(NvU32 cache) {
    return cache == NV_MEMORY_CACHED || cache == NV_MEMORY_WRITEBACK;
}

static uint32_t slice_cache(NvU32 cache) {
    return cpu_cached(cache)                  ? AETHER_SLICE_DEFAULT
           : cache == NV_MEMORY_WRITECOMBINED ? AETHER_SLICE_WRITE_COMBINE
                                              : AETHER_SLICE_UNCACHED;
}

/* The kernel zeroed these pages through its cached map, and DMA sync does
 * nothing on a coherent bus: a dirty line left behind would later land on top
 * of what an uncached mapping wrote. */
static NV_STATUS flush_cached(aether_handle_t memory, size_t size) {
    int64_t address = aether_map_any(0, memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return native_error(address);
    for (size_t offset = 0; offset < size; offset += CACHE_LINE)
        __asm__ volatile("clflush (%0)" : : "r"((uintptr_t)address + offset));
    __asm__ volatile("mfence" : : : "memory");
    return aether_unmap(0, (uintptr_t)address, size) == AETHER_OK
               ? NV_OK
               : NV_ERR_OPERATING_SYSTEM;
}

static NV_STATUS addresses(struct allocation *allocation, NvU64 *out,
                           bool physical, bool contiguous, NvU64 mask) {
    size_t filled = 0;
    for (NvU32 index = 0; filled < allocation->size; ++index) {
        struct aether_dma_run run;
        int result =
            physical ? aether_dma_physical_run(allocation->memory, index, &run)
                     : aether_dma_run(allocation->memory, index, &run);
        if (result != AETHER_OK)
            return native_error(result);
        if (run.length == 0 || run.length % allocation->page != 0 ||
            run.address % allocation->page != 0)
            return NV_ERR_INVALID_STATE;
        size_t take = run.length < allocation->size - filled
                          ? (size_t)run.length
                          : allocation->size - filled;
        if (run.address > mask || take - 1U > mask - run.address)
            return NV_ERR_INVALID_ADDRESS;
        if (contiguous) {
            if (take != allocation->size)
                return NV_ERR_INVALID_STATE;
            out[0] = run.address;
            return NV_OK;
        }
        for (size_t offset = 0; offset < take; offset += allocation->page)
            out[(filled + offset) / allocation->page] = run.address + offset;
        filled += take;
    }
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_alloc_pages(nv_state_t *nv, NvU32 count,
                                     NvU64 page_size, NvBool contiguous,
                                     NvU32 cache, NvBool zeroed,
                                     NvBool unencrypted, NvS32 node,
                                     NvU64 *physical, void **out) {
    /* Native DMA pages are always zeroed and have no encryption attribute. */
    (void)zeroed;
    (void)unencrypted;
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    if (physical == NULL || count == 0)
        return NV_ERR_INVALID_ARGUMENT;
    if (node != -1 ||
        (!cpu_cached(cache) && cache != NV_MEMORY_UNCACHED &&
         cache != NV_MEMORY_UNCACHED_WEAK && cache != NV_MEMORY_WRITECOMBINED))
        return NV_ERR_NOT_SUPPORTED;
    struct aether_kernel_info kernel;
    int64_t copied =
        aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel));
    if (copied != sizeof(kernel))
        return NV_ERR_OPERATING_SYSTEM;
    size_t page = kernel.page_size;
    if (page == 0 || (page & (page - 1U)) != 0 || count > SIZE_MAX / page)
        return NV_ERR_INVALID_ARGUMENT;
    size_t size = (size_t)count * page;
    /* As on Linux, whole chunks are taken and the first `count` pages named. */
    size_t reserved = size;
    if (!contiguous) {
        if (page_size < page || (page_size & (page_size - 1U)) != 0 ||
            size > SIZE_MAX - page_size)
            return NV_ERR_INVALID_ARGUMENT;
        reserved = (size + page_size - 1U) & ~(size_t)(page_size - 1U);
    }
    struct allocation *allocation = ucalloc(1, sizeof(*allocation));
    if (allocation == NULL)
        return NV_ERR_NO_MEMORY;
    int64_t memory =
        nvidia_bus_dma_create(nv != NULL ? nv->os_state : NULL, reserved,
                              contiguous || page_size > page, &allocation->pci);
    if (memory < 0) {
        ufree(allocation);
        return native_error(memory);
    }
    allocation->memory = (aether_handle_t)memory;
    allocation->page = page;
    allocation->size = size;
    allocation->pages = count;
    allocation->cache = cache;
    allocation->contiguous = contiguous;
    ulock_init(&allocation->lock);
    NV_STATUS result =
        addresses(allocation, physical, true, contiguous, UINT64_MAX);
    if (result == NV_OK && !cpu_cached(cache))
        result = flush_cached(allocation->memory, size);
    size_t recorded = contiguous ? 1U : count;
    allocation->physical =
        result == NV_OK ? umalloc(recorded * sizeof(NvU64)) : NULL;
    if (result == NV_OK && allocation->physical == NULL)
        result = NV_ERR_NO_MEMORY;
    if (result != NV_OK) {
        (void)aether_destroy_handle(allocation->memory);
        ufree(allocation);
        return result;
    }
    memcpy(allocation->physical, physical, recorded * sizeof(NvU64));
    ulock_lock(&allocations_lock);
    allocation->next = allocations;
    if (allocations != NULL)
        allocations->previous = allocation;
    allocations = allocation;
    ulock_unlock(&allocations_lock);
    *out = allocation;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_free_pages(nv_state_t *nv, NvU32 count,
                                    NvBool contiguous, NvU32 cache,
                                    void *private) {
    (void)nv;
    struct allocation *allocation = private;
    if (allocation == NULL || allocation->pages != count ||
        allocation->contiguous != contiguous || allocation->cache != cache)
        return NV_ERR_INVALID_ARGUMENT;
    ulock_lock(&allocation->lock);
    if (allocation->mappings != NULL || allocation->dma_mappings != 0) {
        ulock_unlock(&allocation->lock);
        return NV_ERR_INVALID_STATE;
    }
    ulock_lock(&allocations_lock);
    int result = aether_destroy_handle(allocation->memory);
    if (result == AETHER_OK) {
        if (allocation->previous != NULL)
            allocation->previous->next = allocation->next;
        else
            allocations = allocation->next;
        if (allocation->next != NULL)
            allocation->next->previous = allocation->previous;
    }
    ulock_unlock(&allocations_lock);
    ulock_unlock(&allocation->lock);
    if (result != AETHER_OK)
        return native_error(result);
    ufree(allocation->physical);
    ufree(allocation);
    return NV_OK;
}

static NvU64 page_address(const struct allocation *allocation, NvU64 index) {
    return allocation->contiguous
               ? allocation->physical[0] + index * allocation->page
               : allocation->physical[index];
}

/* The mmap offset of sysmem is its physical address, as on Linux. */
NV_STATUS NV_API_CALL nv_alloc_user_mapping(nv_state_t *nv, void *private,
                                            NvU64 page_index, NvU32 page_offset,
                                            NvU64 size, NvU32 protect,
                                            NvU64 *address,
                                            void **mapping_private) {
    (void)nv;
    (void)size;
    (void)protect;
    struct allocation *allocation = private;
    if (allocation == NULL || address == NULL ||
        page_index >= allocation->pages)
        return NV_ERR_INVALID_ARGUMENT;
    *address = page_address(allocation, page_index) + page_offset;
    if (mapping_private != NULL)
        *mapping_private = NULL;
    return NV_OK;
}

void NV_API_CALL nv_free_user_mapping(nv_state_t *nv, void *private,
                                      NvU64 address, void *mapping_private) {
    (void)nv;
    (void)private;
    (void)address;
    (void)mapping_private;
}

NV_STATUS NV_API_CALL os_match_mmap_offset(void *private, NvU64 offset,
                                           NvU64 *page_index) {
    struct allocation *allocation = private;
    if (allocation == NULL || page_index == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    for (NvU64 index = 0; index < allocation->pages; ++index) {
        if (page_address(allocation, index) == offset) {
            *page_index = index;
            return NV_OK;
        }
    }
    return NV_ERR_OBJECT_NOT_FOUND;
}

int nvidia_memory_slice(void *private, uint64_t page_index, uint64_t length,
                        aether_handle_t *out) {
    struct allocation *allocation = private;
    if (allocation == NULL || out == NULL || length == 0 ||
        page_index > allocation->pages ||
        length > (allocation->pages - page_index) * allocation->page)
        return AETHER_INVALID;
    int64_t slice = aether_device_slice(
        allocation->memory, page_index * allocation->page, length,
        AETHER_PROT_READ | AETHER_PROT_WRITE, slice_cache(allocation->cache));
    if (slice < 0)
        return (int)slice;
    *out = (aether_handle_t)slice;
    return AETHER_OK;
}

/* Linux hands out struct page pointers; here a page is its address. */
NV_STATUS NV_API_CALL nv_get_num_phys_pages(void *private, NvU32 *count) {
    struct allocation *allocation = private;
    if (allocation == NULL || count == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *count = allocation->pages;
    return NV_OK;
}

NV_STATUS NV_API_CALL nv_get_phys_pages(void *private, void *pages,
                                        NvU32 *count) {
    struct allocation *allocation = private;
    if (allocation == NULL || pages == NULL || count == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    NvU32 total = *count < allocation->pages ? *count : allocation->pages;
    NvU64 *out = pages;
    for (NvU32 index = 0; index < total; ++index)
        out[index] = page_address(allocation, index);
    *count = total;
    return NV_OK;
}

int nvidia_memory_slice_pages(const NvU64 *pages, size_t count, size_t *taken,
                              aether_handle_t *out) {
    if (pages == NULL || count == 0 || taken == NULL || out == NULL)
        return AETHER_INVALID;
    ulock_lock(&allocations_lock);
    struct allocation *allocation = allocations;
    NvU64 first = 0;
    for (; allocation != NULL; allocation = allocation->next)
        if (os_match_mmap_offset(allocation, pages[0], &first) == NV_OK)
            break;
    int result = AETHER_NOT_FOUND;
    if (allocation != NULL) {
        size_t run = 1;
        while (run < count && first + run < allocation->pages &&
               page_address(allocation, first + run) == pages[run])
            ++run;
        result = nvidia_memory_slice(allocation, first,
                                     (uint64_t)run * allocation->page, out);
        *taken = run;
    }
    ulock_unlock(&allocations_lock);
    return result;
}

void *NV_API_CALL nv_alloc_kernel_mapping(nv_state_t *nv, void *private,
                                          NvU64 page_index, NvU32 page_offset,
                                          NvU64 size, void **out) {
    (void)nv;
    if (out == NULL)
        return NULL;
    *out = NULL;
    struct allocation *allocation = private;
    if (allocation == NULL || size == 0 || page_index >= allocation->pages ||
        page_offset >= allocation->page)
        return NULL;
    size_t offset = (size_t)page_index * allocation->page;
    size_t available = allocation->size - offset - page_offset;
    if (size > available)
        return NULL;
    size_t length = (size_t)size + page_offset;
    length = (length + allocation->page - 1U) & ~(allocation->page - 1U);
    struct cpu_mapping *mapping = ucalloc(1, sizeof(*mapping));
    if (mapping == NULL)
        return NULL;
    if (!cpu_cached(allocation->cache) &&
        nvidia_memory_slice(allocation, page_index, length, &mapping->slice) !=
            AETHER_OK) {
        ufree(mapping);
        return NULL;
    }
    ulock_lock(&allocation->lock);
    int64_t address = aether_map_any(
        0, mapping->slice != 0 ? mapping->slice : allocation->memory,
        mapping->slice != 0 ? 0 : offset, length,
        AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        ulock_unlock(&allocation->lock);
        if (mapping->slice != 0)
            (void)aether_destroy_handle(mapping->slice);
        ufree(mapping);
        return NULL;
    }
    mapping->base = (uintptr_t)address;
    mapping->address = (void *)((uintptr_t)address + page_offset);
    mapping->size = length;
    mapping->next = allocation->mappings;
    allocation->mappings = mapping;
    *out = mapping;
    ulock_unlock(&allocation->lock);
    return mapping->address;
}

void NV_API_CALL nv_free_kernel_mapping(nv_state_t *nv, void *private,
                                        void *address, void *mapping_private) {
    (void)nv;
    struct allocation *allocation = private;
    if (allocation == NULL)
        return;
    ulock_lock(&allocation->lock);
    for (struct cpu_mapping **link = &allocation->mappings; *link != NULL;
         link = &(*link)->next) {
        struct cpu_mapping *mapping = *link;
        if (mapping != mapping_private || mapping->address != address)
            continue;
        if (aether_unmap(0, mapping->base, mapping->size) == AETHER_OK) {
            *link = mapping->next;
            if (mapping->slice != 0)
                (void)aether_destroy_handle(mapping->slice);
            ufree(mapping);
        }
        break;
    }
    ulock_unlock(&allocation->lock);
}

NvBool NV_API_CALL nv_requires_dma_remap(nv_state_t *nv) {
    (void)nv;
    return NV_TRUE;
}

void NV_API_CALL nv_set_dma_address_size(nv_state_t *nv, NvU32 bits) {
    if (bits == 0 || bits > 64)
        return;
    NvU64 mask = UINT64_MAX >> (64U - bits);
    nv->dma_mask = mask;
    if (nv->dma_dev != NULL)
        nv->dma_dev->mask = mask;
}

NV_STATUS NV_API_CALL nv_dma_map_alloc(nv_dma_device_t *device, NvU64 count,
                                       NvU64 *out, NvBool contiguous,
                                       NvBool read_only, void **private) {
    /* Native coherent DMA objects use a shared bidirectional mapping. */
    (void)read_only;
    if (device == NULL || private == NULL || *private == NULL || out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    struct allocation *allocation = *private;
    if (count != allocation->pages || contiguous != allocation->contiguous)
        return NV_ERR_INVALID_ARGUMENT;
    if (!nvidia_bus_dma_matches(device->bus, &allocation->pci))
        return NV_ERR_NOT_SUPPORTED;
    struct dma_mapping *mapping = ucalloc(1, sizeof(*mapping));
    if (mapping == NULL)
        return NV_ERR_NO_MEMORY;
    ulock_lock(&allocation->lock);
    NV_STATUS result = addresses(allocation, out, false, contiguous,
                                 device->mask != 0 ? device->mask : UINT64_MAX);
    if (result == NV_OK)
        result = aether_dma_sync(allocation->memory, 0, allocation->size,
                                 AETHER_DMA_BIDIRECTIONAL) == AETHER_OK
                     ? NV_OK
                     : NV_ERR_OPERATING_SYSTEM;
    if (result == NV_OK) {
        mapping->allocation = allocation;
        mapping->device = device;
        ++allocation->dma_mappings;
        *private = mapping;
    }
    ulock_unlock(&allocation->lock);
    if (result != NV_OK)
        ufree(mapping);
    return result;
}

NV_STATUS NV_API_CALL nv_dma_unmap_alloc(nv_dma_device_t *device, NvU64 count,
                                         NvU64 *addresses, void **private) {
    (void)addresses;
    if (private == NULL || *private == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    struct dma_mapping *mapping = *private;
    struct allocation *allocation = mapping->allocation;
    if (device != mapping->device || count != allocation->pages)
        return NV_ERR_INVALID_ARGUMENT;
    ulock_lock(&allocation->lock);
    int result = aether_dma_sync(allocation->memory, 0, allocation->size,
                                 AETHER_DMA_BIDIRECTIONAL);
    if (result == AETHER_OK) {
        --allocation->dma_mappings;
        *private = NULL;
        ufree(mapping);
    }
    ulock_unlock(&allocation->lock);
    return result == AETHER_OK ? NV_OK : native_error(result);
}
