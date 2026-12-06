#define _GNU_SOURCE
#include "pci-host.h"
#include <aether/io.h>
#include <aether/syscall.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <lkl.h>
#include <lkl_host.h>

struct bar {
    struct bar *next;
    struct aether_device_info info;
    aether_handle_t memory;
    void *mapping;
    uint32_t flags;
    bool probe_low, probe_high;
};

struct dma_extent {
    uint64_t offset;
    struct aether_dma_run run;
};

struct lcompat_pci {
    struct bar *bars, *control;
    struct dma_extent *extents;
    size_t extent_count;
    aether_handle_t ram;
    uintptr_t base;
    uintptr_t vmap_base;
    size_t vmap_size;
    size_t size, page_size;
    uint8_t *page_cache;
    pthread_t poller;
    struct timespec poll_interval;
    atomic_int irq;
    bool polling;
    struct lkl_host_operations original;
    struct lkl_host_operations *operations;
};

/* The LKL host memory callbacks have no context argument. */
static struct lcompat_pci *active;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

const struct aether_device_info *
lcompat_pci_identity(const struct lcompat_pci *pci) {
    return &pci->control->info;
}

void lcompat_pci_host_set_irq_interval(struct lcompat_pci *pci,
                                       unsigned int microseconds) {
    pci->poll_interval =
        (struct timespec){.tv_sec = microseconds / 1000000,
                          .tv_nsec = (microseconds % 1000000) * 1000};
}

static struct bar *find_region(uint64_t physical, size_t length) {
    for (struct bar *b = active->bars; b; b = b->next)
        if (b->info.resource == AETHER_DEVICE_RESOURCE_MMIO &&
            physical >= b->info.address && length <= b->info.size &&
            physical - b->info.address <= b->info.size - length)
            return b;
    return NULL;
}

int64_t lcompat_pci_gather(struct lcompat_pci *pci,
                           const unsigned long *addresses, size_t pages,
                           size_t page_size, bool iomem, uint32_t protections,
                           uint32_t cache) {
    struct aether_device_range *ranges = calloc(pages, sizeof(*ranges));
    if (!ranges)
        return -ENOMEM;
    aether_handle_t source = pci->ram;
    uint64_t base = pci->base, size = pci->size;
    int64_t result = -EINVAL;
    pthread_mutex_lock(&cache_lock);
    if (iomem) {
        struct bar *b = pages ? find_region(addresses[0], page_size) : NULL;
        if (!b)
            goto out;
        source = b->memory;
        base = b->info.address;
        size = b->info.size;
    }
    size_t count = 0;
    for (size_t i = 0; i < pages; ++i) {
        if (addresses[i] < base || (addresses[i] % page_size) ||
            page_size > size || addresses[i] - base > size - page_size)
            goto out;
        uint64_t offset = addresses[i] - base;
        if (!iomem && cache == AETHER_SLICE_DEFAULT &&
            pci->page_cache[offset / page_size] !=
                pci->page_cache[(addresses[0] - base) / page_size])
            goto out;
        if (count &&
            offset == ranges[count - 1].offset + ranges[count - 1].length)
            ranges[count - 1].length += page_size;
        else
            ranges[count++] = (struct aether_device_range){offset, page_size};
    }
    if (!iomem && pages && cache == AETHER_SLICE_DEFAULT)
        cache = pci->page_cache[(addresses[0] - base) / page_size];
    result = aether_device_gather(source, ranges, count, protections, cache);
    if (result < 0)
        result = -ENOMEM;
out:
    pthread_mutex_unlock(&cache_lock);
    free(ranges);
    return result;
}

static void *map_io(long physical, unsigned long size) {
    if (!size)
        return NULL;
    struct bar *b = find_region((unsigned long)physical, size);
    if (!b)
        return active->original.ioremap(physical, size);
    return (char *)b->mapping + ((unsigned long)physical - b->info.address);
}

static int physical_io(const void *addr, unsigned long size,
                       unsigned long *out) {
    uintptr_t address = (uintptr_t)addr;
    for (struct bar *b = active->bars; b; b = b->next) {
        uintptr_t base = (uintptr_t)b->mapping;
        if (base && address >= base && size <= b->info.size &&
            address - base <= b->info.size - size) {
            *out = b->info.address + address - base;
            return 0;
        }
    }
    return -ENOENT;
}

static int access_port(uintptr_t port, void *val, int size, int write) {
    if (size != 1 && size != 2 && size != 4)
        return -EINVAL;
    uint32_t value = UINT32_MAX;
    for (struct bar *b = active->bars; b; b = b->next) {
        if (b->info.resource != AETHER_DEVICE_RESOURCE_IOPORT ||
            port < b->info.address || (unsigned)size > b->info.size ||
            port - b->info.address > b->info.size - (unsigned)size)
            continue;
        if (aether_device_access(b->memory, true) != AETHER_OK)
            return -EACCES;
        if (write) {
            memcpy(&value, val, size);
            if (size == 1)
                aether_io_write8(port, value);
            else if (size == 2)
                aether_io_write16(port, value);
            else
                aether_io_write32(port, value);
        } else if (size == 1)
            value = aether_io_read8(port);
        else if (size == 2)
            value = aether_io_read16(port);
        else
            value = aether_io_read32(port);
        (void)aether_device_access(b->memory, false);
        break;
    }
    if (!write)
        memcpy(val, &value, size);
    return 0;
}

static int access_io(const volatile void *addr, void *val, int size,
                     int write) {
    uintptr_t address = (uintptr_t)addr;
    if (address <= UINT16_MAX)
        return access_port(address, val, size, write);
    for (struct bar *b = active->bars; b; b = b->next) {
        uintptr_t base = (uintptr_t)b->mapping;
        if (!base || address < base || size <= 0 ||
            (unsigned)size > b->info.size ||
            address - base > b->info.size - (unsigned)size)
            continue;
#define ACCESS(type)                                                           \
    do {                                                                       \
        type v;                                                                \
        if (write) {                                                           \
            memcpy(&v, val, sizeof(v));                                        \
            *(volatile type *)addr = v;                                        \
        } else {                                                               \
            v = *(const volatile type *)addr;                                  \
            memcpy(val, &v, sizeof(v));                                        \
        }                                                                      \
    } while (0)
        switch (size) {
        case 1:
            ACCESS(uint8_t);
            break;
        case 2:
            ACCESS(uint16_t);
            break;
        case 4:
            ACCESS(uint32_t);
            break;
        case 8:
            ACCESS(uint64_t);
            break;
        default:
            return -EINVAL;
        }
#undef ACCESS
        return 0;
    }
    return active->original.iomem_access(addr, val, size, write);
}

int lcompat_pci_host_reserve_ram(struct lcompat_pci *pci, size_t size) {
    if (!size || size % pci->page_size)
        return -EINVAL;
    if (pci->ram)
        return pci->size == size ? 0 : -EBUSY;
    /* The backing handle is shared by the direct map, vmalloc aliases and
     * exported pages. Keep the device's DMA addresses separate from CPU VAs. */
    int64_t h = aether_dma_create_runs(pci->control->memory, size);
    if (h < 0)
        return -ENOMEM;
    struct dma_extent *extents = NULL;
    int result = -ENOMEM;
    size_t offset = 0;
    uint32_t index = 0;
    while (offset < size) {
        struct aether_dma_run run;
        if (aether_dma_run((aether_handle_t)h, index, &run) != AETHER_OK ||
            !run.length || run.length > size - offset) {
            result = -EIO;
            goto fail;
        }
        struct dma_extent *next =
            reallocarray(extents, (size_t)index + 1, sizeof(*next));
        if (!next)
            goto fail;
        extents = next;
        extents[index++] = (struct dma_extent){offset, run};
        offset += run.length;
    }
    uint8_t *cache = calloc(size / pci->page_size, 1);
    if (!cache)
        goto fail;
    pci->ram = (aether_handle_t)h;
    pci->extents = extents;
    pci->extent_count = index;
    pci->page_cache = cache;
    pci->size = size;
    return 0;
fail:
    free(extents);
    aether_destroy_handle((aether_handle_t)h);
    return result;
}

static void ram_init(unsigned long size) {
    (void)lcompat_pci_host_reserve_ram(active, size);
}

static uint32_t cache_mode(enum lkl_prot prot) {
    if (prot & LKL_PROT_UNCACHED)
        return AETHER_SLICE_UNCACHED;
    if (prot & LKL_PROT_WRITE_COMBINE)
        return AETHER_SLICE_WRITE_COMBINE;
    return AETHER_SLICE_DEFAULT;
}

static int map_range(void *address, aether_handle_t source,
                     unsigned long offset, unsigned long size, uint32_t prot,
                     uint32_t cache, bool replace) {
    aether_handle_t view = source;
    if (cache != AETHER_SLICE_DEFAULT) {
        int64_t h = aether_device_slice(source, offset, size, prot, cache);
        if (h < 0)
            return -ENOMEM;
        view = (aether_handle_t)h;
        offset = 0;
    }
    struct aether_map_options options = {
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_FIXED | (replace ? AETHER_MAP_REPLACE : 0),
        .hint = (uintptr_t)address,
        .memory = view,
        .offset = offset,
        .length = size,
        .protections = prot};
    int64_t mapped = aether_map(&options);
    if (view != source)
        aether_destroy_handle(view);
    return mapped < 0 ? -ENOMEM : 0;
}

static int set_ram_cache(void *address, unsigned long size,
                         enum lkl_prot prot) {
    uintptr_t offset = (uintptr_t)address - active->base;
    if (offset > active->size || size > active->size - offset || !size ||
        (size | offset) % active->page_size)
        return -EINVAL;
    uint32_t cache = cache_mode(prot);
    pthread_mutex_lock(&cache_lock);
    int ret = map_range(address, active->ram, offset, size,
                        AETHER_PROT_READ | AETHER_PROT_WRITE, cache, true);
    if (!ret)
        memset(active->page_cache + offset / active->page_size, cache,
               size / active->page_size);
    pthread_mutex_unlock(&cache_lock);
    return ret;
}

/* LKL's page tables and the host libc share one address space. Hold the
 * entire vmalloc interval, including holes between Linux mappings. */
static unsigned long reserve_vmalloc(unsigned long hint, unsigned long size) {
    struct aether_map_options options = {.version = AETHER_MAP_OPTIONS_VERSION,
                                         .flags = AETHER_MAP_ANONYMOUS,
                                         .hint = hint,
                                         .length = size};
    int64_t address = aether_map(&options);
    if (address < 0) {
        fprintf(stderr,
                "lcompat: could not reserve %lu bytes for vmalloc: %lld\n",
                size, (long long)address);
        return 0;
    }
    active->vmap_base = (uintptr_t)address;
    active->vmap_size = size;
    return active->vmap_base;
}

static bool in_vmalloc(uintptr_t address, size_t size) {
    return active->vmap_base && address >= active->vmap_base &&
           size <= active->vmap_size &&
           address - active->vmap_base <= active->vmap_size - size;
}

static int unmap_shared(void *addr, unsigned long size) {
    if (in_vmalloc((uintptr_t)addr, size)) {
        struct aether_map_options options = {
            .version = AETHER_MAP_OPTIONS_VERSION,
            .flags =
                AETHER_MAP_ANONYMOUS | AETHER_MAP_FIXED | AETHER_MAP_REPLACE,
            .hint = (uintptr_t)addr,
            .length = size};
        return aether_map(&options) < 0 ? -1 : 0;
    }
    return aether_unmap(0, (uintptr_t)addr, size) == AETHER_OK ? 0 : -1;
}

/* A direct-map VA is also an LKL physical address. Check the whole interval
 * against PCI BARs, including when the host moves our requested mapping. */
static uintptr_t ram_base(uintptr_t base, size_t size) {
    const uintptr_t limit = UINT64_C(1) << 39; /* LKL's three-level tables */
    while (base < limit && size <= limit - base) {
        uintptr_t next = base;
        for (struct bar *b = active->bars; b; b = b->next) {
            uint64_t start = b->info.address;
            if (b->info.resource != AETHER_DEVICE_RESOURCE_MMIO ||
                start >= base + size || !b->info.size)
                continue;
            if (b->info.size >= limit - start)
                return 0;
            uint64_t end = start + b->info.size;
            if (end > next)
                next = end;
        }
        if (next == base)
            return base;
        base = (next + active->page_size - 1) & ~(active->page_size - 1);
    }
    return 0;
}

static void *map_ram(uintptr_t hint, size_t size, uint32_t protections) {
    struct aether_map_options options = {.version = AETHER_MAP_OPTIONS_VERSION,
                                         .hint = ram_base(hint, size),
                                         .memory = active->ram,
                                         .length = size,
                                         .protections = protections};
    while (options.hint) {
        int64_t mapped = aether_map(&options);
        if (mapped < 0)
            return NULL;
        uintptr_t base = (uintptr_t)mapped;
        uintptr_t next = base >= options.hint ? ram_base(base, size) : 0;
        if (next && next == base) {
            active->base = base;
            return (void *)active->base;
        }
        if (aether_unmap(0, base, size) != AETHER_OK)
            return NULL;
        options.hint = next;
    }
    return NULL;
}

static void *map_shared(void *address, unsigned long offset, unsigned long size,
                        enum lkl_prot prot) {
    aether_handle_t memory = active->ram;
    if (!memory || !active->size)
        return NULL;
    uint32_t flags = 0;
    if (prot & LKL_PROT_READ)
        flags |= AETHER_PROT_READ;
    if (prot & LKL_PROT_WRITE)
        flags |= AETHER_PROT_WRITE;
    if (!active->base)
        return !offset && size == active->size
                   ? map_ram((uintptr_t)address, size, flags)
                   : NULL;
    if (offset > active->size || size > active->size - offset) {
        uint64_t physical = active->base + offset;
        struct bar *b = find_region(physical, size);
        if (!b)
            return NULL;
        offset = physical - b->info.address;
        memory = b->memory;
    }
    uint32_t cache = cache_mode(prot);
    bool replace = in_vmalloc((uintptr_t)address, size);
    if (memory == active->ram && cache == AETHER_SLICE_DEFAULT) {
        unsigned long done = 0;
        pthread_mutex_lock(&cache_lock);
        while (done < size) {
            size_t index = (offset + done) / active->page_size;
            unsigned long bytes = active->page_size;
            cache = active->page_cache[index];
            while (bytes < size - done &&
                   active->page_cache[index + bytes / active->page_size] ==
                       cache)
                bytes += active->page_size;
            if (map_range((char *)address + done, memory, offset + done, bytes,
                          flags, cache, replace)) {
                if (done)
                    (void)unmap_shared(address, done);
                pthread_mutex_unlock(&cache_lock);
                return NULL;
            }
            done += bytes;
        }
        pthread_mutex_unlock(&cache_lock);
        return address;
    }
    return map_range(address, memory, offset, size, flags, cache, replace)
               ? NULL
               : address;
}

static void free_pages(void *addr, unsigned long size) {
    (void)unmap_shared(addr, size);
}

static struct lkl_pci_dev *add_device(const char *name, void *ram,
                                      unsigned long size) {
    (void)name;
    if ((uintptr_t)ram != active->base || size != active->size)
        return NULL;
    return (struct lkl_pci_dev *)active;
}

static void *poll_interrupt(void *arg) {
    struct lcompat_pci *pci = arg;
    int irq;
    while ((irq = atomic_load(&pci->irq)) > 0) {
        (void)lkl_trigger_irq(irq);
        nanosleep(&pci->poll_interval, NULL);
    }
    return NULL;
}

static int init_irq(struct lkl_pci_dev *handle, int irq) {
    struct lcompat_pci *pci = (void *)handle;
    if (irq <= 0)
        return -EINVAL;
    atomic_store(&pci->irq, irq);
    int err = pthread_create(&pci->poller, NULL, poll_interrupt, pci);
    pci->polling = !err;
    if (err)
        atomic_store(&pci->irq, 0);
    return -err;
}

static void remove_device(struct lkl_pci_dev *handle) {
    struct lcompat_pci *pci = (void *)handle;
    atomic_store(&pci->irq, 0);
}

static struct bar *config_bar(int where, bool *high) {
    unsigned index = (unsigned)(where - 0x10) / 4;
    for (struct bar *b = active->bars; b; b = b->next) {
        *high = index != b->info.pci_bar;
        if (!*high ||
            ((b->flags & 7U) == 4U && index == (unsigned)b->info.pci_bar + 1))
            return b;
    }
    return NULL;
}

static int config_read(struct lkl_pci_dev *handle, int where, int size,
                       void *value) {
    (void)handle;
    if (size != 1 && size != 2 && size != 4)
        return -EINVAL;
    int64_t bits = aether_pci_read(active->control->memory, where, size);
    if (bits < 0)
        return -EIO;
    if (where >= 0x10 && where < 0x28) {
        bool high;
        struct bar *b = config_bar(where, &high);
        if (!b)
            bits = 0;
        else if (high ? b->probe_high : b->probe_low) {
            uint64_t mask = ~(b->info.size - 1) | b->flags;
            bits = (uint32_t)(mask >> ((high ? 32 : 0) + (where % 4) * 8));
        }
    } else if (where >= 0x30 && where < 0x34)
        bits = 0; /* The catalog does not expose a writable PCI ROM BAR. */
    uint32_t result = (uint32_t)bits;
    memcpy(value, &result, size);
    return size;
}

static int config_write(struct lkl_pci_dev *handle, int where, int size,
                        void *value) {
    (void)handle;
    if (size != 1 && size != 2 && size != 4)
        return -EINVAL;
    uint32_t bits = 0;
    memcpy(&bits, value, size);
    if ((where >= 0x10 && where < 0x28) || (where >= 0x30 && where < 0x34)) {
        /* Linux sizes BARs by writing ones. The Aether PCI enumerator owns
         * their placement, so consume these probes in the virtual bridge. */
        if (where < 0x28 && size == 4) {
            bool high;
            struct bar *b = config_bar(where, &high);
            if (b)
                *(high ? &b->probe_high : &b->probe_low) = bits == UINT32_MAX;
        }
        return size;
    }
    return aether_pci_write(active->control->memory, where, size, bits) ==
                   AETHER_OK
               ? size
               : -EIO;
}

static void *resource(struct lkl_pci_dev *handle, unsigned long size,
                      int index) {
    (void)handle;
    for (struct bar *b = active->bars; b; b = b->next)
        if (b->info.pci_bar == index && b->mapping && size == b->info.size)
            return (void *)(uintptr_t)b->info.address;
    return NULL;
}

static unsigned long long dma_address(struct lkl_pci_dev *handle, void *addr,
                                      unsigned long size) {
    struct lcompat_pci *pci = (void *)handle;
    uintptr_t address = (uintptr_t)addr;
    if (address < pci->base || !size)
        return 0;
    uint64_t offset = address - pci->base;
    size_t first = 0, end = pci->extent_count;
    while (first < end) {
        size_t mid = first + (end - first) / 2;
        const struct dma_extent *e = &pci->extents[mid];
        if (offset < e->offset)
            end = mid;
        else if (offset - e->offset >= e->run.length)
            first = mid + 1;
        else {
            uint64_t delta = offset - e->offset;
            return size <= e->run.length - delta ? e->run.address + delta : 0;
        }
    }
    return 0;
}

static void dma_unmap(struct lkl_pci_dev *handle, unsigned long long address,
                      unsigned long size) {
    (void)handle;
    (void)address;
    (void)size;
    /* Coherent domain mappings live for the lifetime of the backing object. */
}

static struct lkl_dev_pci_ops pci_ops = {.add = add_device,
                                         .remove = remove_device,
                                         .irq_init = init_irq,
                                         .read = config_read,
                                         .write = config_write,
                                         .resource_alloc = resource,
                                         .map_page = dma_address,
                                         .unmap_page = dma_unmap};

static int open_bar(struct lcompat_pci *pci,
                    const struct aether_device_info *info) {
    struct bar *b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    int64_t h = aether_pci_open_bar(info->index);
    if (h < 0) {
        free(b);
        return (int)h;
    }
    b->info = *info;
    b->memory = (aether_handle_t)h;
    b->next = pci->bars;
    pci->bars = b;
    int64_t value = aether_pci_read(b->memory, 0x10 + info->pci_bar * 4U, 4);
    if (value < 0)
        return -EIO;
    b->flags = (uint32_t)value & ((value & 1) ? 3U : 15U);
    if (info->resource == AETHER_DEVICE_RESOURCE_MMIO) {
        if (!(info->flags & AETHER_DEVICE_DMA_COHERENT))
            return -ENOTSUP;
        int64_t mapped = aether_map_any(0, b->memory, 0, info->size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (mapped < 0)
            return -ENOMEM;
        b->mapping = (void *)(uintptr_t)mapped;
        pci->control = b;
    }
    return 0;
}

int lcompat_pci_host_open(const char *slot, struct lkl_host_operations *ops,
                          struct lcompat_pci **out) {
    if (active)
        return -EBUSY;
    struct lcompat_pci *pci = calloc(1, sizeof(*pci));
    if (!pci)
        return -ENOMEM;
    lcompat_pci_host_set_irq_interval(pci, 1000);
    int result = 0;
    struct aether_device_info info;
    for (uint64_t offset = 0;; offset += sizeof(info)) {
        int64_t n = aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &info,
                                           sizeof(info));
        if (!n)
            break;
        if (n != sizeof(info)) {
            result = -EIO;
            break;
        }
        if (info.kind != AETHER_DEVICE_PCI_BAR)
            continue;
        char name[sizeof("ffff:ff:ff.f")];
        snprintf(name, sizeof(name), "%04x:%02x:%02x.%x", info.pci_segment,
                 info.pci_bus, info.pci_slot, info.pci_function);
        if (!strcmp(slot, name) && (result = open_bar(pci, &info)) != 0)
            break;
    }
    if (result || !pci->control) {
        lcompat_pci_host_close(pci);
        return result ? result : -ENODEV;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        lcompat_pci_host_close(pci);
        return -EINVAL;
    }
    pci->page_size = page_size;
    active = pci;
    pci->original = *ops;
    pci->operations = ops;
    ops->pci_ops = &pci_ops;
    ops->iomem_physical = physical_io;
    ops->set_memory_cache = set_ram_cache;
    ops->shmem_init = ram_init;
    ops->reserve_vmalloc = reserve_vmalloc;
    ops->shmem_mmap = map_shared;
    ops->munmap = unmap_shared;
    ops->page_free = free_pages;
    ops->ioremap = map_io;
    ops->iomem_access = access_io;
    *out = pci;
    return 0;
}

void lcompat_pci_host_close(struct lcompat_pci *pci) {
    if (!pci)
        return;
    if (pci->polling) {
        atomic_store(&pci->irq, 0);
        pthread_join(pci->poller, NULL);
    }
    if (pci->operations)
        *pci->operations = pci->original;
    if (pci == active)
        active = NULL;
    if (pci->vmap_base)
        (void)aether_unmap(0, pci->vmap_base, pci->vmap_size);
    free(pci->page_cache);
    free(pci->extents);
    while (pci->bars) {
        struct bar *b = pci->bars;
        pci->bars = b->next;
        if (b->mapping)
            aether_unmap(0, (uintptr_t)b->mapping, b->info.size);
        aether_destroy_handle(b->memory);
        free(b);
    }
    /* Closing the last BAR quiesces DMA before the backing pages are freed. */
    if (pci->ram)
        aether_destroy_handle(pci->ram);
    free(pci);
}
