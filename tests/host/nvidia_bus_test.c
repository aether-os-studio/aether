#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <aether/syscall.h>
#include <aether/io.h>
#include <aether/umalloc.h>
#include <aether/lock.h>
#include <gpu/nvidia-open/bus.h>
#include <os-interface.h>

static struct aether_device_info catalog[5];
static size_t allocations, handles, mappings, attempts, fail_allocation;
static uint32_t page, fail_open;
static bool fail_map, fail_unmap, fail_configuration;
static uint8_t configuration[4096];
static int dma_error;
static uint32_t device_class = 3;

struct mapping {
    struct mapping *next;
    void *address;
    size_t size;
};
static struct mapping *mapped;

void ulock_lock(struct ulock *lock) {
    assert(atomic_exchange_explicit(&lock->word, 1, memory_order_acquire) == 0);
}

void ulock_unlock(struct ulock *lock) {
    assert(atomic_exchange_explicit(&lock->word, 0, memory_order_release) == 1);
}

void *ucalloc(size_t count, size_t size) {
    if (++attempts == fail_allocation)
        return NULL;
    void *data = calloc(count, size);
    assert(data != NULL);
    ++allocations;
    return data;
}

void ufree(void *data) {
    if (data != NULL) {
        assert(allocations != 0);
        --allocations;
        free(data);
    }
}

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *out,
                               size_t size) {
    if (selector == AETHER_INFO_BASIC) {
        assert(offset == 0 && size == sizeof(struct aether_kernel_info));
        *(struct aether_kernel_info *)out =
            (struct aether_kernel_info){.page_size = page};
        return (int64_t)size;
    }
    assert(selector == AETHER_INFO_DEVICES && size == sizeof(catalog[0]));
    size_t index = (size_t)offset / size;
    if (index >= sizeof(catalog) / sizeof(catalog[0]))
        return 0;
    memcpy(out, &catalog[index], size);
    return (int64_t)size;
}

int64_t aether_device_open(aether_handle_t authority, uint32_t index) {
    assert(authority == 7 && index >= 1 && index <= 5);
    if (index == fail_open)
        return AETHER_DENIED;
    ++handles;
    return index + 100;
}

int64_t aether_device_config(aether_handle_t authority, uint32_t index,
                             uint32_t offset, uint32_t width) {
    assert(authority == 7 && index == 2 && offset == 8 && width == 4);
    return fail_configuration ? AETHER_FAULT : (int64_t)device_class << 24;
}

int64_t aether_pci_read(aether_handle_t device, uint32_t offset,
                        uint32_t width) {
    assert(device == 102);
    assert((width == 1 || width == 2 || width == 4) && offset <= 4096 - width);
    if (fail_configuration)
        return AETHER_FAULT;
    if (offset == 0 && width == 4)
        return (uint32_t)catalog[1].pci_device << 16 | catalog[1].pci_vendor;
    if (offset == 8 && width == 4)
        return device_class << 24;
    uint32_t value = 0;
    memcpy(&value, configuration + offset, width);
    return value;
}

int aether_pci_write(aether_handle_t device, uint32_t offset, uint32_t width,
                     uint32_t value) {
    assert(device == 102);
    assert((width == 1 || width == 2 || width == 4) && offset <= 4096 - width);
    if (fail_configuration)
        return AETHER_FAULT;
    memcpy(configuration + offset, &value, width);
    return AETHER_OK;
}

int aether_destroy_handle(aether_handle_t handle) {
    assert(handle > 100 && handles != 0);
    --handles;
    return AETHER_OK;
}

int64_t aether_dma_create(aether_handle_t device, size_t size) {
    assert(device == 102 && size == page * 3U);
    if (dma_error != 0)
        return dma_error;
    ++handles;
    return 500;
}

int64_t aether_dma_create_runs(aether_handle_t device, size_t size) {
    return aether_dma_create(device, size);
}

int64_t aether_device_slice(aether_handle_t memory, uint64_t offset,
                            uint64_t length, uint32_t protections,
                            uint32_t cache) {
    (void)memory, (void)offset, (void)length, (void)protections, (void)cache;
    return AETHER_NOT_SUPPORTED;
}

int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       size_t offset, size_t size, uint32_t protections) {
    assert(space == 0 && offset % page == 0 && size % page == 0);
    assert(protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    if (fail_map)
        return AETHER_FAULT;
    struct mapping *entry = malloc(sizeof(*entry));
    assert(entry != NULL);
    entry->address = calloc(1, size);
    assert(entry->address != NULL);
    entry->size = size;
    entry->next = mapped;
    mapped = entry;
    ++mappings;
    assert(memory == 102 || memory == 103);
    return (int64_t)(uintptr_t)entry->address;
}

int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    assert(space == 0);
    if (fail_unmap)
        return AETHER_BUSY;
    struct mapping **link = &mapped;
    while (*link != NULL) {
        struct mapping *entry = *link;
        if ((uintptr_t)entry->address == address) {
            assert(entry->size == size && mappings != 0);
            *link = entry->next;
            --mappings;
            free(entry->address);
            free(entry);
            return AETHER_OK;
        }
        link = &entry->next;
    }
    abort();
}

void aether_io_barrier(void) { atomic_thread_fence(memory_order_seq_cst); }

static void clean(void) {
    assert(allocations == 0 && handles == 0 && mappings == 0 && mapped == NULL);
}

static void setup(void) {
    catalog[0] = (struct aether_device_info){
        .kind = AETHER_DEVICE_PCI_HOST,
        .resource = AETHER_DEVICE_RESOURCE_PCI_CONFIG,
        .index = 1,
        .address = 0xe0000000U,
        .size = 0x1000000U,
        .pci_bus = 2};
    catalog[1] =
        (struct aether_device_info){.kind = AETHER_DEVICE_PCI_BAR,
                                    .resource = AETHER_DEVICE_RESOURCE_MMIO,
                                    .index = 2,
                                    .address = 0xf0000000U,
                                    .size = 0x20000U,
                                    .pci_bus = 3,
                                    .pci_slot = 1,
                                    .pci_function = 1,
                                    .pci_vendor = 0x10de,
                                    .pci_device = 0x2684};
    catalog[2] = catalog[1];
    catalog[2].index = 3;
    catalog[2].pci_bar = 1;
    catalog[2].address = UINT64_C(0x100000000);
    catalog[2].size = UINT64_C(1) << 35;
    catalog[3] = catalog[1];
    catalog[3].index = 4;
    catalog[3].pci_slot = 2;
    catalog[4] = catalog[1];
    catalog[4].index = 5;
    catalog[4].pci_bar = 5;
    catalog[4].resource = AETHER_DEVICE_RESOURCE_IOPORT;
    catalog[4].address = 0x300;
    catalog[4].size = 256;
}

static void map_ranges(void) {
    struct nvidia_bus bus;
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_OK);
    assert(handles == 3 && mappings == 0 && allocations == 3);
    assert(bus.device == 102);
    void *address;
    assert(nvidia_bus_map(&bus, 0x300, 4, &address) == AETHER_DENIED);
    assert(nvidia_bus_map(&bus, UINT64_MAX - 7, SIZE_MAX, &address) ==
           AETHER_DENIED);
    assert(nvidia_bus_map(&bus, catalog[2].address + catalog[2].size - 1, 2,
                          &address) == AETHER_DENIED);
    fail_map = true;
    assert(nvidia_bus_map(&bus, catalog[2].address, 64, &address) ==
           AETHER_FAULT);
    fail_map = false;
    assert(allocations == 3 && mappings == 0);
    fail_allocation = attempts + 1;
    assert(nvidia_bus_map(&bus, catalog[2].address, 64, &address) ==
           AETHER_NO_MEMORY);
    fail_allocation = 0;
    void *addresses[80];
    for (size_t index = 0; index < 80; ++index)
        assert(nvidia_bus_map(&bus, catalog[2].address + index * 4096 + 3, 65,
                              &addresses[index]) == AETHER_OK);
    assert(mappings == 80 && allocations == 83);
    assert(nvidia_bus_unmap(&bus, addresses[0], 64) == AETHER_NOT_FOUND);
    fail_unmap = true;
    assert(nvidia_bus_unmap(&bus, addresses[0], 65) == AETHER_BUSY);
    assert(mappings == 80 && allocations == 83);
    fail_unmap = false;
    assert(nvidia_bus_unmap(&bus, addresses[0], 65) == AETHER_OK);
    assert(nvidia_bus_unmap(&bus, addresses[0], 65) == AETHER_NOT_FOUND);
    nvidia_bus_close(&bus);
    nvidia_bus_close(&bus);
    clean();
}

static void unwind(void) {
    struct nvidia_bus bus;
    for (size_t nth = 1; nth <= 3; ++nth) {
        fail_allocation = attempts + nth;
        assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_NO_MEMORY);
        clean();
    }
    fail_allocation = 0;
    fail_open = 3;
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_DENIED);
    fail_open = 0;
    clean();
    fail_configuration = true;
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_FAULT);
    fail_configuration = false;
    clean();
    device_class = 2;
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_NOT_FOUND);
    /* Another driver's function is turned away before any BAR is opened. */
    assert(handles == 0);
    device_class = 3;
    clean();
    uint32_t saved = page;
    page = 3;
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_INVALID);
    page = saved;
    clean();
}

static void rm_callbacks(void) {
    struct nvidia_bus bus, duplicate;
    NvU16 vendor = 0, device = 0;
    NvU32 dword = 0;
    NvU16 word = 0;
    NvU8 byte = 0;
    assert(os_pci_init_handle(0, 3, 1, 1, &vendor, &device) == NULL);
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_OK);
    assert(nvidia_bus_open(&duplicate, 7, &catalog[1]) == AETHER_BUSY);
    assert(handles == 3 && mappings == 0 && allocations == 3);
    void *handle = os_pci_init_handle(0, 3, 1, 1, &vendor, &device);
    assert(handle == &bus && vendor == 0x10de && device == 0x2684);
    assert(os_pci_init_handle(1, 3, 1, 1, &vendor, &device) == NULL);
    assert(os_pci_init_handle(0, 3, 1, 1, NULL, &device) == NULL);
    assert(os_pci_init_handle(0, 3, 2, 1, &vendor, &device) == NULL);
    assert(os_pci_read_dword(handle, 0, &dword) == NV_OK);
    assert(dword == 0x268410deU);
    assert(os_pci_write_dword(handle, 0xffc, 0xdeadbeefU) == NV_OK);
    assert(os_pci_read_word(handle, 0xffe, &word) == NV_OK && word == 0xdead);
    assert(os_pci_write_word(handle, 0xffe, 0xabcd) == NV_OK);
    assert(os_pci_write_byte(handle, 0xfff, 0x12) == NV_OK);
    assert(os_pci_read_dword(handle, 0xffc, &dword) == NV_OK);
    assert(dword == 0x12cdbeefU);
    assert(os_pci_read_byte(handle, 0xfff, &byte) == NV_OK && byte == 0x12);
    assert(os_pci_read_dword(handle, 4096, &dword) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_read_dword(handle, UINT32_MAX, &dword) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_read_word(handle, 3, &word) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_read_dword(handle, 0, NULL) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_read_byte((void *)1, 0, &byte) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_write_word(handle, 4095, 1) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_write_dword(handle, 1, 1) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_remove_supported() == NV_FALSE);

    assert(os_map_kernel_space(0, 4096, NV_MEMORY_UNCACHED) == NULL);
    assert(os_map_kernel_space(catalog[2].address, 0, NV_MEMORY_UNCACHED) ==
           NULL);
    assert(os_map_kernel_space(catalog[2].address, 64, NV_MEMORY_CACHED) ==
           NULL);
    void *address = os_map_kernel_space(catalog[2].address + 3, 65,
                                        NV_MEMORY_WRITECOMBINED);
    assert(address != NULL && mappings == 1);
    os_unmap_kernel_space(address, 64);
    assert(mappings == 1);
    os_unmap_kernel_space(address, 65);
    assert(mappings == 0);
    fail_map = true;
    assert(os_map_kernel_space(catalog[2].address, 64, NV_MEMORY_UNCACHED) ==
           NULL);
    fail_map = false;
    nvidia_bus_close(&bus);
    assert(os_pci_read_dword(handle, 0, &dword) == NV_ERR_INVALID_ARGUMENT);
    assert(os_pci_init_handle(0, 3, 1, 1, &vendor, &device) == NULL);
    clean();
}

static void dma_capability(void) {
    struct nvidia_bus bus, other = {0};
    struct aether_device_info pci;
    assert(nvidia_bus_dma_create(NULL, page * 3U, false, &pci) ==
           AETHER_NOT_FOUND);
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_OK);
    assert(nvidia_bus_dma_create(&bus, page * 3U, false, &pci) ==
           AETHER_NOT_SUPPORTED);
    nvidia_bus_close(&bus);
    catalog[1].flags |= AETHER_DEVICE_DMA_COHERENT;
    assert(nvidia_bus_open(&bus, 7, &catalog[1]) == AETHER_OK);
    assert(nvidia_bus_dma_create(&other, page * 3U, false, &pci) ==
           AETHER_NOT_FOUND);
    assert(nvidia_bus_dma_create(NULL, page * 3U, false, &pci) == 500);
    assert(nvidia_bus_dma_matches(&bus, &pci));
    assert(!nvidia_bus_dma_matches(&other, &pci));
    ++pci.pci_slot;
    assert(!nvidia_bus_dma_matches(&bus, &pci));
    assert(aether_destroy_handle(500) == AETHER_OK);
    dma_error = AETHER_NO_MEMORY;
    assert(nvidia_bus_dma_create(&bus, page * 3U, true, &pci) ==
           AETHER_NO_MEMORY);
    dma_error = 0;
    nvidia_bus_close(&bus);
    assert(!nvidia_bus_dma_matches(&bus, &pci));
    catalog[1].flags &= ~AETHER_DEVICE_DMA_COHERENT;
    clean();
}

int main(void) {
    setup();
    page = 4096;
    map_ranges();
    unwind();
    rm_callbacks();
    dma_capability();
    page = 65536;
    map_ranges();
    unwind();
    rm_callbacks();
    dma_capability();
    puts("nvidia: PCI capabilities, lazy BAR mapping and failure cleanup "
         "passed");
    return 0;
}
