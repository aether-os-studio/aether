#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../drivers/gpu/nvidia-open/memory.c"

struct native_memory {
    struct native_memory *next;
    aether_handle_t handle;
    size_t size, mappings, base;
    bool contiguous;
    uint32_t cache;
    int fd;
};

struct native_mapping {
    struct native_mapping *next;
    struct native_memory *memory;
    void *address;
    size_t length;
};

static struct native_memory *memories;
static struct native_mapping *mappings;
static struct nvidia_bus bus;
static size_t allocation_count, attempts, fail_allocation, page = 4096;
static bool fail_create, fail_physical, fail_dma, fail_map, fail_unmap,
    fail_sync, fail_slice;
static bool online = true;
static uint64_t next_handle = 100;
static size_t maps, unmaps, slices;
static uint32_t last_slice_cache;

void *umalloc(size_t size) {
    if (++attempts == fail_allocation)
        return NULL;
    void *pointer = malloc(size);
    assert(pointer != NULL);
    ++allocation_count;
    return pointer;
}

void *ucalloc(size_t count, size_t size) {
    assert(count == 0 || size <= SIZE_MAX / count);
    void *pointer = umalloc(count * size);
    if (pointer != NULL)
        memset(pointer, 0, count * size);
    return pointer;
}

void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocation_count != 0);
        --allocation_count;
        free(pointer);
    }
}

void ulock_init(struct ulock *lock) { atomic_init(&lock->word, 0); }
void ulock_lock(struct ulock *lock) {
    assert(atomic_exchange_explicit(&lock->word, 1, memory_order_acquire) == 0);
}
void ulock_unlock(struct ulock *lock) {
    assert(atomic_exchange_explicit(&lock->word, 0, memory_order_release) == 1);
}

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *out,
                               size_t size) {
    assert(selector == AETHER_INFO_BASIC && offset == 0 &&
           size == sizeof(struct aether_kernel_info));
    *(struct aether_kernel_info *)out =
        (struct aether_kernel_info){.page_size = (uint32_t)page};
    return (int64_t)size;
}

int64_t nvidia_bus_dma_create(struct nvidia_bus *requested, size_t size,
                              bool contiguous, struct aether_device_info *pci) {
    assert(requested == NULL || requested == &bus);
    if (fail_create)
        return AETHER_NO_MEMORY;
    struct native_memory *memory = calloc(1, sizeof(*memory));
    assert(memory != NULL);
    memory->fd = memfd_create("nvidia-memory-test", 0);
    assert(memory->fd >= 0 && ftruncate(memory->fd, (off_t)size) == 0);
    memory->handle = ++next_handle;
    memory->size = size;
    memory->contiguous = contiguous;
    memory->next = memories;
    memories = memory;
    *pci = (struct aether_device_info){.pci_slot = 1};
    return (int64_t)memory->handle;
}

bool nvidia_bus_dma_matches(struct nvidia_bus *requested,
                            const struct aether_device_info *pci) {
    return online && requested == &bus && pci->pci_slot == 1;
}

static struct native_memory *find_memory(aether_handle_t handle) {
    for (struct native_memory *memory = memories; memory != NULL;
         memory = memory->next)
        if (memory->handle == handle)
            return memory;
    abort();
}

int aether_destroy_handle(aether_handle_t handle) {
    for (struct native_memory **link = &memories; *link != NULL;
         link = &(*link)->next) {
        struct native_memory *memory = *link;
        if (memory->handle != handle)
            continue;
        assert(memory->mappings == 0);
        *link = memory->next;
        assert(close(memory->fd) == 0);
        free(memory);
        return AETHER_OK;
    }
    abort();
}

int aether_dma_physical_run(aether_handle_t handle, uint32_t index,
                            struct aether_dma_run *run) {
    if (fail_physical)
        return AETHER_FAULT;
    struct native_memory *memory = find_memory(handle);
    size_t stride = memory->contiguous ? memory->size : page * 2;
    size_t offset = (size_t)index * stride;
    if (offset >= memory->size)
        return AETHER_NOT_FOUND;
    size_t length = memory->size - offset;
    if (length > stride)
        length = stride;
    *run = (struct aether_dma_run){.address = UINT64_C(0x10000000) +
                                              (uint64_t)index * page * 4,
                                   .length = length};
    return AETHER_OK;
}

int aether_dma_run(aether_handle_t handle, uint32_t index,
                   struct aether_dma_run *run) {
    if (fail_dma)
        return AETHER_FAULT;
    int result = aether_dma_physical_run(handle, index, run);
    if (result == AETHER_OK)
        run->address += UINT64_C(0x1000000000);
    return result;
}

int aether_dma_sync(aether_handle_t handle, size_t offset, size_t length,
                    uint32_t direction) {
    struct native_memory *memory = find_memory(handle);
    assert(offset == 0 && length == memory->size &&
           direction == AETHER_DMA_BIDIRECTIONAL);
    return fail_sync ? AETHER_FAULT : AETHER_OK;
}

int64_t aether_device_slice(aether_handle_t memory, uint64_t offset,
                            uint64_t length, uint32_t protections,
                            uint32_t cache) {
    struct native_memory *source = find_memory(memory);
    assert(offset % page == 0 && length % page == 0 && length != 0 &&
           offset + length <= source->size &&
           protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    if (fail_slice)
        return AETHER_NO_MEMORY;
    struct native_memory *slice = calloc(1, sizeof(*slice));
    assert(slice != NULL);
    slice->fd = dup(source->fd);
    assert(slice->fd >= 0);
    slice->handle = ++next_handle;
    slice->size = (size_t)length;
    slice->base = source->base + (size_t)offset;
    slice->cache = cache;
    slice->next = memories;
    memories = slice;
    ++slices;
    last_slice_cache = cache;
    return (int64_t)slice->handle;
}

int64_t aether_map_any(aether_handle_t space, aether_handle_t handle,
                       size_t offset, size_t length, uint32_t protections) {
    struct native_memory *memory = find_memory(handle);
    assert(space == 0 && offset % page == 0 && length % page == 0 &&
           offset <= memory->size && length <= memory->size - offset &&
           protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    if (fail_map)
        return AETHER_NO_MEMORY;
    struct native_mapping *mapping = malloc(sizeof(*mapping));
    assert(mapping != NULL);
    mapping->address = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED,
                            memory->fd, (off_t)(memory->base + offset));
    assert(mapping->address != MAP_FAILED);
    mapping->length = length;
    mapping->memory = memory;
    mapping->next = mappings;
    mappings = mapping;
    ++memory->mappings;
    ++maps;
    return (int64_t)(uintptr_t)mapping->address;
}

int aether_unmap(aether_handle_t space, uint64_t address, size_t length) {
    assert(space == 0);
    if (fail_unmap)
        return AETHER_BUSY;
    for (struct native_mapping **link = &mappings; *link != NULL;
         link = &(*link)->next) {
        struct native_mapping *mapping = *link;
        if ((uintptr_t)mapping->address != address)
            continue;
        assert(mapping->length == length);
        assert(munmap(mapping->address, length) == 0);
        --mapping->memory->mappings;
        *link = mapping->next;
        ++unmaps;
        free(mapping);
        return AETHER_OK;
    }
    abort();
}

static void clean(void) {
    assert(memories == NULL && mappings == NULL && allocation_count == 0);
}

static void failures(void) {
    void *allocation = (void *)1;
    NvU64 physical[3];
    assert(os_alloc_mem(NULL, 3) == NV_ERR_INVALID_ARGUMENT);
    assert(os_alloc_mem(&allocation, 0) == NV_ERR_INVALID_ARGUMENT &&
           allocation == NULL);
    fail_allocation = attempts + 1;
    assert(os_alloc_mem(&allocation, 10) == NV_ERR_NO_MEMORY &&
           allocation == NULL);
    fail_allocation = 0;
    assert(os_alloc_mem(&allocation, 10) == NV_OK);
    os_free_mem(allocation);
    assert(nv_alloc_pages(NULL, 0, page, false, NV_MEMORY_CACHED, true, false,
                          -1, physical,
                          &allocation) == NV_ERR_INVALID_ARGUMENT);
    assert(allocation == NULL);
    assert(nv_alloc_pages(NULL, 3, page, false, NV_MEMORY_DEFAULT, true, false,
                          -1, physical, &allocation) == NV_ERR_NOT_SUPPORTED);
    assert(nv_alloc_pages(NULL, 3, page, false, NV_MEMORY_CACHED, true, false,
                          0, physical, &allocation) == NV_ERR_NOT_SUPPORTED);
    assert(nv_alloc_pages(NULL, 3, page - 1, false, NV_MEMORY_CACHED, true,
                          false, -1, physical,
                          &allocation) == NV_ERR_INVALID_ARGUMENT);
    assert(nv_alloc_pages(NULL, 3, page * 3, false, NV_MEMORY_CACHED, true,
                          false, -1, physical,
                          &allocation) == NV_ERR_INVALID_ARGUMENT);
    fail_map = true;
    assert(nv_alloc_pages(NULL, 3, page, false, NV_MEMORY_UNCACHED, true, false,
                          -1, physical, &allocation) == NV_ERR_NO_MEMORY);
    fail_map = false;
    assert(allocation == NULL);
    fail_allocation = attempts + 1;
    assert(nv_alloc_pages(NULL, 3, page, false, NV_MEMORY_CACHED, true, false,
                          -1, physical, &allocation) == NV_ERR_NO_MEMORY);
    fail_allocation = 0;
    fail_create = true;
    assert(nv_alloc_pages(NULL, 3, page, false, NV_MEMORY_CACHED, true, false,
                          -1, physical, &allocation) == NV_ERR_NO_MEMORY);
    fail_create = false;
    fail_physical = true;
    assert(nv_alloc_pages(NULL, 3, page, false, NV_MEMORY_CACHED, true, false,
                          -1, physical,
                          &allocation) == NV_ERR_OPERATING_SYSTEM);
    fail_physical = false;
    assert(allocation == NULL);
    clean();
}

static void lifetime(bool contiguous) {
    enum { PAGES = 70, MAPPINGS = 80 };
    NvU64 physical[PAGES], dma[PAGES];
    struct nv_dma_device device = {.bus = &bus};
    nv_state_t nv = {.os_state = &bus, .dma_dev = &device};
    void *allocation;
    assert(nv_alloc_pages(&nv, PAGES, page, contiguous, NV_MEMORY_CACHED, true,
                          false, -1, physical, &allocation) == NV_OK);
    assert(physical[0] == 0x10000000);
    if (!contiguous) {
        assert(physical[1] == physical[0] + page);
        assert(physical[2] == physical[0] + page * 4);
    }
    void *mapping, *alias_mapping;
    uint8_t *address =
        nv_alloc_kernel_mapping(&nv, allocation, 1, 3, page * 2, &mapping);
    assert(address != NULL && *address == 0);
    address[1] = 0x5a;
    uint8_t *alias =
        nv_alloc_kernel_mapping(&nv, allocation, 1, 4, 1, &alias_mapping);
    assert(alias != NULL && *alias == 0x5a);
    assert(nv_free_pages(&nv, PAGES, contiguous, NV_MEMORY_CACHED,
                         allocation) == NV_ERR_INVALID_STATE);
    void *invalid;
    assert(nv_alloc_kernel_mapping(&nv, allocation, PAGES, 0, 1, &invalid) ==
           NULL);
    assert(nv_alloc_kernel_mapping(&nv, allocation, 0, (NvU32)page, 1,
                                   &invalid) == NULL);
    assert(nv_alloc_kernel_mapping(&nv, allocation, 0, 0, UINT64_MAX,
                                   &invalid) == NULL);
    fail_map = true;
    assert(nv_alloc_kernel_mapping(&nv, allocation, 0, 0, 1, &invalid) == NULL);
    fail_map = false;
    fail_allocation = attempts + 1;
    assert(nv_alloc_kernel_mapping(&nv, allocation, 0, 0, 1, &invalid) == NULL);
    fail_allocation = 0;
    fail_unmap = true;
    nv_free_kernel_mapping(&nv, allocation, address, mapping);
    assert(address[1] == 0x5a);
    fail_unmap = false;
    nv_free_kernel_mapping(&nv, allocation, address + 1, mapping);
    assert(address[1] == 0x5a);
    nv_free_kernel_mapping(&nv, allocation, address, mapping);
    nv_free_kernel_mapping(&nv, allocation, alias, alias_mapping);

    void *dma_private = allocation;
    assert(nv_requires_dma_remap(&nv));
    nv_set_dma_address_size(&nv, 32);
    assert(nv.dma_mask == UINT32_MAX && device.mask == UINT32_MAX);
    assert(nv_dma_map_alloc(&device, PAGES, dma, contiguous, false,
                            &dma_private) == NV_ERR_INVALID_ADDRESS &&
           dma_private == allocation);
    nv_set_dma_address_size(&nv, 64);
    assert(device.mask == UINT64_MAX);
    online = false;
    assert(nv_dma_map_alloc(&device, PAGES, dma, contiguous, false,
                            &dma_private) == NV_ERR_NOT_SUPPORTED);
    online = true;
    assert(nv_dma_map_alloc(&device, PAGES - 1, dma, contiguous, false,
                            &dma_private) == NV_ERR_INVALID_ARGUMENT);
    fail_sync = true;
    assert(nv_dma_map_alloc(&device, PAGES, dma, contiguous, false,
                            &dma_private) == NV_ERR_OPERATING_SYSTEM &&
           dma_private == allocation);
    fail_sync = false;
    fail_dma = true;
    assert(nv_dma_map_alloc(&device, PAGES, dma, contiguous, false,
                            &dma_private) == NV_ERR_OPERATING_SYSTEM &&
           dma_private == allocation);
    fail_dma = false;

    void *cpu[MAPPINGS], *gpu[MAPPINGS], *tokens[MAPPINGS];
    for (size_t index = 0; index < MAPPINGS; ++index) {
        cpu[index] =
            nv_alloc_kernel_mapping(&nv, allocation, 0, 0, 1, &tokens[index]);
        gpu[index] = allocation;
        assert(cpu[index] != NULL);
        assert(nv_dma_map_alloc(&device, PAGES, dma, contiguous, true,
                                &gpu[index]) == NV_OK);
        assert(dma[0] == physical[0] + UINT64_C(0x1000000000));
    }
    for (size_t index = 0; index < MAPPINGS; ++index)
        nv_free_kernel_mapping(&nv, allocation, cpu[index], tokens[index]);
    assert(nv_free_pages(&nv, PAGES, contiguous, NV_MEMORY_CACHED,
                         allocation) == NV_ERR_INVALID_STATE);
    fail_sync = true;
    assert(nv_dma_unmap_alloc(&device, PAGES, dma, &gpu[0]) ==
           NV_ERR_OPERATING_SYSTEM);
    assert(gpu[0] != NULL);
    fail_sync = false;
    struct nv_dma_device other_device = {.bus = &bus};
    assert(nv_dma_unmap_alloc(&other_device, PAGES, dma, &gpu[0]) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(nv_dma_unmap_alloc(&device, PAGES - 1, dma, &gpu[0]) ==
           NV_ERR_INVALID_ARGUMENT);
    for (size_t index = 0; index < MAPPINGS; ++index) {
        assert(nv_dma_unmap_alloc(&device, PAGES, dma, &gpu[index]) == NV_OK);
        assert(gpu[index] == NULL);
    }
    assert(nv_free_pages(&nv, PAGES - 1, contiguous, NV_MEMORY_CACHED,
                         allocation) == NV_ERR_INVALID_ARGUMENT);
    assert(nv_free_pages(&nv, PAGES, contiguous, NV_MEMORY_CACHED,
                         allocation) == NV_OK);
    clean();
}

/* The GSP queue: a size short of the 2 MiB pages RM asks to have it in. */
static void chunks(void) {
    enum { PAGES = 3 };
    NvU64 physical[PAGES + 1] = {[PAGES] = 0x1234};
    void *allocation;
    assert(nv_alloc_pages(NULL, PAGES, page * 4, false, NV_MEMORY_CACHED, true,
                          false, -1, physical, &allocation) == NV_OK);
    struct native_memory *memory =
        find_memory(((struct allocation *)allocation)->memory);
    assert(memory->size == page * 4 && memory->contiguous);
    assert(physical[0] == 0x10000000 && physical[1] == physical[0] + page);
    assert(physical[2] == physical[0] + page * 2 && physical[PAGES] == 0x1234);
    assert(nv_free_pages(NULL, PAGES, false, NV_MEMORY_CACHED, allocation) ==
           NV_OK);
    clean();
}

static void uncached(NvU32 cache, uint32_t expected) {
    enum { PAGES = 3 };
    NvU64 physical[PAGES];
    void *allocation, *mapping, *invalid;
    size_t mapped = maps, unmapped = unmaps, sliced = slices;
    assert(nv_alloc_pages(NULL, PAGES, page, true, cache, true, false, -1,
                          physical, &allocation) == NV_OK);
    /* Flushed through a cached mapping that is gone before any alias exists. */
    assert(maps == mapped + 1 && unmaps == unmapped + 1 && slices == sliced);
    uint8_t *address =
        nv_alloc_kernel_mapping(NULL, allocation, 1, 3, 1, &invalid);
    assert(address != NULL && slices == sliced + 1);
    assert(last_slice_cache == expected);
    address[0] = 0x5a;
    uint8_t *other =
        nv_alloc_kernel_mapping(NULL, allocation, 0, 0, page * 2, &mapping);
    assert(other != NULL && other[page + 3] == 0x5a);
    assert(nv_free_pages(NULL, PAGES, true, cache, allocation) ==
           NV_ERR_INVALID_STATE);
    nv_free_kernel_mapping(NULL, allocation, address, invalid);
    nv_free_kernel_mapping(NULL, allocation, other, mapping);
    fail_slice = true;
    assert(nv_alloc_kernel_mapping(NULL, allocation, 0, 0, 1, &invalid) ==
           NULL);
    fail_slice = false;
    fail_map = true;
    assert(nv_alloc_kernel_mapping(NULL, allocation, 0, 0, 1, &invalid) ==
           NULL);
    fail_map = false;
    assert(nv_free_pages(NULL, PAGES, true, cache, allocation) == NV_OK);
    clean();
}

int main(void) {
    for (size_t index = 0; index < 2; ++index) {
        page = index == 0 ? 4096 : 65536;
        failures();
        lifetime(false);
        lifetime(true);
        chunks();
        uncached(NV_MEMORY_UNCACHED, AETHER_SLICE_UNCACHED);
        uncached(NV_MEMORY_UNCACHED_WEAK, AETHER_SLICE_UNCACHED);
        uncached(NV_MEMORY_WRITECOMBINED, AETHER_SLICE_WRITE_COMBINE);
    }
    puts("nvidia: physical/DMA addresses, shared CPU mappings and allocation "
         "lifetime passed");
    return 0;
}
