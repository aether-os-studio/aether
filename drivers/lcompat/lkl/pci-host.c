#include "pci-host.h"
#include "host-thread.h"
#include "native.h"
#include <aether/io.h>
#include <aether/ipc.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <lkl.h>
#include <lkl_host.h>

#define PCI_BUS_NUMBERS_OFFSET 0x18U

struct bar {
    struct bar *next;
    struct aether_device_info info;
    aether_handle_t memory;
    void *mapping;
    uint32_t flags;
    bool probe_low, probe_high;
};

struct pci_bridge {
    struct pci_bridge *next;
    struct aether_device_info info;
    uint32_t bus_numbers;
    uint8_t *configuration;
    uint8_t *cached;
    bool exposed;
};

struct dma_extent {
    uint64_t offset;
    struct aether_dma_run run;
};

struct wc_mapping {
    struct wc_mapping *next;
    uintptr_t base, returned;
    uint64_t physical;
    size_t size;
};

struct lcompat_pci {
    struct bar *bars, *control;
    struct pci_bridge *bridges;
    aether_handle_t devices;
    struct wc_mapping *wc_mappings;
    struct dma_extent *extents;
    size_t extent_count;
    aether_handle_t ram;
    uintptr_t base;
    uintptr_t vmap_base;
    size_t vmap_size;
    size_t size, page_size;
    uint8_t root_bus;
    uint8_t *page_cache;
    lkl_thread_t poller, presence;
    uint64_t poll_interval;
    atomic_int irq;
    atomic_bool closing;
    struct lkl_host_operations original;
    struct lkl_host_operations *operations;
};

/* The LKL host memory callbacks have no context argument. */
static struct lcompat_pci *active;
static struct ulock cache_lock = ULOCK_INITIALIZER;
static struct ulock bridge_config_lock = ULOCK_INITIALIZER;

const struct aether_device_info *
lcompat_pci_identity(const struct lcompat_pci *pci) {
    return &pci->control->info;
}

static bool device_present(const struct lcompat_pci *pci) {
    const struct bar *bar = pci->control;
    int64_t identity = aether_pci_read(bar->memory, 0, 4);
    return identity >= 0 &&
           (uint32_t)identity ==
               ((uint32_t)bar->info.pci_device << 16 | bar->info.pci_vendor);
}

static void watch_presence(void *argument) {
    struct lcompat_pci *pci = argument;
    bool missing = false;
    while (!atomic_load_explicit(&pci->closing, memory_order_acquire)) {
        bool present = device_present(pci);
        /* Avoid Linux teardown if workers are waiting for removed hardware. */
        if (!present && missing)
            aether_program_exit(0);
        missing = !present;
        lcompat_delay(UINT64_C(250000000));
    }
}

static void pci_slot(const struct aether_device_info *info, char name[13]) {
    usnprintf(name, 13, "%04x:%02x:%02x.%x", info->pci_segment, info->pci_bus,
              info->pci_slot, info->pci_function);
}

static int add_bridge(struct lcompat_pci *pci,
                      const struct aether_device_info *info) {
    int64_t numbers = aether_device_config(pci->devices, info->index,
                                           PCI_BUS_NUMBERS_OFFSET, 4);
    if (numbers < 0)
        return lcompat_errno(numbers);

    struct pci_bridge *bridge = ucalloc(1, sizeof(*bridge));
    if (!bridge)
        return -ENOMEM;
    bridge->info = *info;
    bridge->bus_numbers = (uint32_t)numbers;
    uint8_t primary = (uint8_t)bridge->bus_numbers;
    uint8_t secondary = (uint8_t)(bridge->bus_numbers >> 8);
    uint8_t subordinate = (uint8_t)(bridge->bus_numbers >> 16);
    if (primary != info->pci_bus || secondary <= primary ||
        subordinate < secondary) {
        ufree(bridge);
        return 0;
    }
    bridge->next = pci->bridges;
    pci->bridges = bridge;
    return 0;
}

static void free_bridge(struct pci_bridge *bridge) {
    ufree(bridge->configuration);
    ufree(bridge->cached);
    ufree(bridge);
}

static int select_bridge_chain(struct lcompat_pci *pci) {
    uint8_t bus = pci->control->info.pci_bus;
    while (true) {
        struct pci_bridge *parent = NULL;
        for (struct pci_bridge *bridge = pci->bridges; bridge;
             bridge = bridge->next) {
            uint8_t primary = (uint8_t)bridge->bus_numbers;
            uint8_t secondary = (uint8_t)(bridge->bus_numbers >> 8);
            if (secondary == bus && primary == bridge->info.pci_bus) {
                parent = bridge;
                break;
            }
        }
        if (!parent)
            break;
        parent->exposed = true;
        bus = parent->info.pci_bus;
    }
    pci->root_bus = bus;

    struct pci_bridge **link = &pci->bridges;
    while (*link) {
        struct pci_bridge *bridge = *link;
        if (!bridge->exposed) {
            *link = bridge->next;
            free_bridge(bridge);
            continue;
        }
        bridge->configuration = ucalloc(1, AETHER_PCI_CONFIG_SPACE_SIZE);
        bridge->cached = ucalloc(AETHER_PCI_CONFIG_SPACE_SIZE / 4, 1);
        if (!bridge->configuration || !bridge->cached)
            return -ENOMEM;
        for (unsigned int byte = 0; byte < 4; ++byte)
            bridge->configuration[PCI_BUS_NUMBERS_OFFSET + byte] =
                (uint8_t)(bridge->bus_numbers >> (byte * 8));
        bridge->cached[PCI_BUS_NUMBERS_OFFSET / 4] = 1;
        link = &bridge->next;
    }
    return 0;
}

int lcompat_pci_discover(const struct aether_bootstrap *boot, const char *path,
                         const char *const *aliases) {
    if (!boot->devices || boot->argument_count != 1)
        return -EINVAL;
    struct aether_archive archive = {0};
    int result = 0;
    char previous[13] = {0};
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t n = aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &info,
                                           sizeof(info));
        if (n != sizeof(info)) {
            if (n && !result)
                result = -EIO;
            break;
        }
        if (info.kind != AETHER_DEVICE_PCI_BAR)
            continue;
        char slot[sizeof(previous)] = {0};
        pci_slot(&info, slot);
        /* The catalog emits all BARs of a function together. */
        if (!memcmp(previous, slot, sizeof(slot)))
            continue;
        memcpy(previous, slot, sizeof(slot));
        int64_t revision =
            aether_device_config(boot->devices, info.index, 8, 4);
        if (revision < 0)
            continue;
        char alias[sizeof(
            "pci:v00000000d00000000sv00000000sd00000000bc00sc00i00")];
        usnprintf(alias, sizeof(alias),
                  "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X",
                  info.pci_vendor, info.pci_device, info.pci_subsystem_vendor,
                  info.pci_subsystem_device, (unsigned)revision >> 24,
                  ((unsigned)revision >> 16) & 255U,
                  ((unsigned)revision >> 8) & 255U);
        if (!lcompat_matches(alias, aliases))
            continue;
        if (!archive.data) {
            int error = lcompat_archive_open(boot, &archive);
            if (error)
                return error;
        }
        aether_handle_t child;
        int error = lcompat_spawn(boot, &archive, path, slot, &child);
        if (error) {
            lcompat_log("lcompat: %s: failed to start %s (%d)", path, slot,
                        error);
            if (!result)
                result = error;
        } else {
            (void)aether_destroy_handle(child);
        }
    }
    lcompat_archive_close(&archive);
    return result;
}

void lcompat_pci_host_set_irq_interval(struct lcompat_pci *pci,
                                       unsigned int microseconds) {
    pci->poll_interval = (uint64_t)microseconds * 1000;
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
    struct aether_device_range *ranges = ucalloc(pages, sizeof(*ranges));
    if (!ranges)
        return -ENOMEM;
    aether_handle_t source = pci->ram;
    uint64_t base = pci->base, size = pci->size;
    int64_t result = -EINVAL;
    ulock_lock(&cache_lock);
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
    ulock_unlock(&cache_lock);
    ufree(ranges);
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

static void *map_io_wc(long address, unsigned long size) {
    uint64_t physical = (unsigned long)address;
    struct bar *bar = size ? find_region(physical, size) : NULL;
    if (!bar)
        return map_io(address, size);

    size_t mask = active->page_size - 1;
    size_t head = physical & mask;
    if (size > SIZE_MAX - head - mask)
        return NULL;
    uint64_t start = physical - head;
    size_t bytes = (head + size + mask) & ~mask;
    if (find_region(start, bytes) != bar)
        return map_io(address, size);

    struct wc_mapping *mapping = umalloc(sizeof(*mapping));
    if (!mapping)
        return NULL;
    uint32_t protections = AETHER_PROT_READ | AETHER_PROT_WRITE;
    int64_t view =
        aether_device_slice(bar->memory, start - bar->info.address, bytes,
                            protections, AETHER_SLICE_WRITE_COMBINE);
    int64_t base = view;
    if (view >= 0) {
        base = aether_map_any(0, view, 0, bytes, protections);
        (void)aether_destroy_handle(view);
    }
    if (base < 0) {
        ufree(mapping);
        return NULL;
    }
    *mapping = (struct wc_mapping){.next = active->wc_mappings,
                                   .base = (uintptr_t)base,
                                   .returned = (uintptr_t)base + head,
                                   .physical = start,
                                   .size = bytes};
    active->wc_mappings = mapping;
    return (void *)mapping->returned;
}

static void drop_wc_mapping(struct wc_mapping **link) {
    struct wc_mapping *mapping = *link;
    *link = mapping->next;
    (void)aether_unmap(0, mapping->base, mapping->size);
    ufree(mapping);
}

static void unmap_io(void *address) {
    /* The other ioremap addresses are offsets into the lifetime BAR maps. */
    for (struct wc_mapping **link = &active->wc_mappings; *link;
         link = &(*link)->next) {
        if ((*link)->returned == (uintptr_t)address) {
            drop_wc_mapping(link);
            return;
        }
    }
}

static int physical_io(const void *addr, unsigned long size,
                       unsigned long *out) {
    uintptr_t address = (uintptr_t)addr;
    for (const struct wc_mapping *m = active->wc_mappings; m; m = m->next) {
        if (address >= m->base && size <= m->size &&
            address - m->base <= m->size - size) {
            *out = m->physical + address - m->base;
            return 0;
        }
    }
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
    unsigned long physical;
    if (size > 0 && !physical_io((const void *)addr, size, &physical)) {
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
            urealloc(extents, ((size_t)index + 1) * sizeof(*next));
        if (!next)
            goto fail;
        extents = next;
        extents[index++] = (struct dma_extent){offset, run};
        offset += run.length;
    }
    uint8_t *cache = ucalloc(size / pci->page_size, 1);
    if (!cache)
        goto fail;
    pci->ram = (aether_handle_t)h;
    pci->extents = extents;
    pci->extent_count = index;
    pci->page_cache = cache;
    pci->size = size;
    return 0;
fail:
    ufree(extents);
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
    ulock_lock(&cache_lock);
    int ret = map_range(address, active->ram, offset, size,
                        AETHER_PROT_READ | AETHER_PROT_WRITE, cache, true);
    if (!ret)
        memset(active->page_cache + offset / active->page_size, cache,
               size / active->page_size);
    ulock_unlock(&cache_lock);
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
        lcompat_log("lcompat: could not reserve %lu bytes for vmalloc: %lld\n",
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
        ulock_lock(&cache_lock);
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
                ulock_unlock(&cache_lock);
                return NULL;
            }
            done += bytes;
        }
        ulock_unlock(&cache_lock);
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

static unsigned int root_bus(struct lkl_pci_dev *handle) {
    const struct lcompat_pci *pci = (const void *)handle;
    return pci->root_bus;
}

static void poll_interrupt(void *arg) {
    struct lcompat_pci *pci = arg;
    int irq;
    while ((irq = atomic_load(&pci->irq)) > 0) {
        uint64_t next =
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + pci->poll_interval;
        (void)lkl_trigger_irq(irq);
        /* IRQ delivery can run the LKL handler and its softirqs here. */
        (void)aether_wait_queues(NULL, 0, next);
    }
}

static int init_irq(struct lkl_pci_dev *handle, int irq) {
    struct lcompat_pci *pci = (void *)handle;
    if (irq <= 0)
        return -EINVAL;
    atomic_store(&pci->irq, irq);
    pci->poller = aether_lkl_thread_create(poll_interrupt, pci);
    if (pci->poller)
        return 0;
    atomic_store(&pci->irq, 0);
    return -ENOMEM;
}

static void remove_device(struct lkl_pci_dev *handle) {
    struct lcompat_pci *pci = (void *)handle;
    atomic_store(&pci->irq, 0);
}

static struct bar *config_bar(struct lcompat_pci *pci, int where, bool *high) {
    unsigned index = (unsigned)(where - 0x10) / 4;
    for (struct bar *b = pci->bars; b; b = b->next) {
        *high = index != b->info.pci_bar;
        if (!*high ||
            ((b->flags & 7U) == 4U && index == (unsigned)b->info.pci_bar + 1))
            return b;
    }
    return NULL;
}

static struct pci_bridge *find_bridge(struct lcompat_pci *pci, unsigned int bus,
                                      unsigned int devfn) {
    for (struct pci_bridge *bridge = pci->bridges; bridge;
         bridge = bridge->next) {
        if (bridge->info.pci_bus == bus &&
            bridge->info.pci_slot == devfn >> 3 &&
            bridge->info.pci_function == (devfn & 7U))
            return bridge;
    }
    return NULL;
}

static int bridge_config_access(struct lcompat_pci *pci,
                                struct pci_bridge *bridge, int where, int size,
                                uint32_t *value, bool write) {
    if (where < 0 || (size != 1 && size != 2 && size != 4) || where % size ||
        (unsigned int)where > AETHER_PCI_CONFIG_SPACE_SIZE - (unsigned int)size)
        return -EINVAL;

    /* The host exposes bridge windows, while bridge BARs and ROM have no
     * backing. BAR sizing writes must read back zero for them. */
    if ((where >= 0x10 && (unsigned int)where < PCI_BUS_NUMBERS_OFFSET) ||
        (where >= 0x38 && where < 0x3c)) {
        if (!write)
            *value = 0;
        return size;
    }

    ulock_lock(&bridge_config_lock);
    unsigned int end = (unsigned int)where + (unsigned int)size;
    for (unsigned int offset = (unsigned int)where & ~3U; offset < end;
         offset += 4) {
        unsigned int index = offset / 4;
        if (bridge->cached[index])
            continue;
        int64_t dword =
            aether_device_config(pci->devices, bridge->info.index, offset, 4);
        if (dword < 0) {
            ulock_unlock(&bridge_config_lock);
            return -EIO;
        }
        for (unsigned int byte = 0; byte < 4; ++byte)
            bridge->configuration[offset + byte] =
                (uint8_t)((uint64_t)dword >> (byte * 8));
        bridge->cached[index] = 1;
    }

    if (write) {
        for (int byte = 0; byte < size; ++byte)
            bridge->configuration[where + byte] =
                (uint8_t)(*value >> (byte * 8));
    } else {
        *value = 0;
        for (int byte = 0; byte < size; ++byte)
            *value |= (uint32_t)bridge->configuration[where + byte]
                      << (byte * 8);
    }
    ulock_unlock(&bridge_config_lock);
    return size;
}

static bool is_gpu_function(const struct lcompat_pci *pci, unsigned int bus,
                            unsigned int devfn) {
    return pci->control->info.pci_bus == bus &&
           pci->control->info.pci_slot == devfn >> 3 &&
           pci->control->info.pci_function == (devfn & 7U);
}

static int config_read(struct lkl_pci_dev *handle, unsigned int bus,
                       unsigned int devfn, int where, int size, void *value) {
    struct lcompat_pci *pci = (void *)handle;
    if (size != 1 && size != 2 && size != 4)
        return -EINVAL;

    struct pci_bridge *bridge = find_bridge(pci, bus, devfn);
    if (bridge) {
        uint32_t bits;
        int result =
            bridge_config_access(pci, bridge, where, size, &bits, false);
        if (result < 0)
            return result;
        memcpy(value, &bits, size);
        return size;
    }
    if (!is_gpu_function(pci, bus, devfn))
        return -ENODEV;

    int64_t bits = aether_pci_read(pci->control->memory, where, size);
    if (bits < 0)
        return -EIO;
    if (where >= 0x10 && where < 0x28) {
        bool high;
        struct bar *b = config_bar(pci, where, &high);
        if (!b)
            bits = 0;
        else if (high ? b->probe_high : b->probe_low) {
            uint64_t mask = ~(b->info.size - 1) | b->flags;
            bits = (uint32_t)(mask >> ((high ? 32 : 0) + (where % 4) * 8));
        }
    } else if (where >= 0x30 && where < 0x34) {
        bits = 0; /* The catalog does not expose a writable PCI ROM BAR. */
    }
    uint32_t result = (uint32_t)bits;
    memcpy(value, &result, size);
    return size;
}

static int config_write(struct lkl_pci_dev *handle, unsigned int bus,
                        unsigned int devfn, int where, int size, void *value) {
    struct lcompat_pci *pci = (void *)handle;
    if (size != 1 && size != 2 && size != 4)
        return -EINVAL;
    uint32_t bits = 0;
    memcpy(&bits, value, size);
    struct pci_bridge *bridge = find_bridge(pci, bus, devfn);
    if (bridge)
        return bridge_config_access(pci, bridge, where, size, &bits, true);
    if (!is_gpu_function(pci, bus, devfn))
        return -ENODEV;
    if ((where >= 0x10 && where < 0x28) || (where >= 0x30 && where < 0x34)) {
        /* Linux sizes BARs by writing ones. The Aether PCI enumerator owns
         * their placement, so consume these probes in the virtual bridge. */
        if (where < 0x28 && size == 4) {
            bool high;
            struct bar *b = config_bar(pci, where, &high);
            if (b)
                *(high ? &b->probe_high : &b->probe_low) = bits == UINT32_MAX;
        }
        return size;
    }
    return aether_pci_write(pci->control->memory, where, size, bits) ==
                   AETHER_OK
               ? size
               : -EIO;
}

static void *resource(struct lkl_pci_dev *handle, unsigned long size,
                      int index) {
    struct lcompat_pci *pci = (void *)handle;
    for (struct bar *b = pci->bars; b; b = b->next)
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
                                         .root_bus = root_bus,
                                         .read = config_read,
                                         .write = config_write,
                                         .resource_alloc = resource,
                                         .map_page = dma_address,
                                         .unmap_page = dma_unmap};

static int open_bar(struct lcompat_pci *pci, aether_handle_t devices,
                    const struct aether_device_info *info) {
    struct bar *b = ucalloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    int64_t h = aether_device_open(devices, info->index);
    if (h < 0) {
        ufree(b);
        return lcompat_errno(h);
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
            return -EOPNOTSUPP;
        int64_t mapped = aether_map_any(0, b->memory, 0, info->size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (mapped < 0)
            return -ENOMEM;
        b->mapping = (void *)(uintptr_t)mapped;
        pci->control = b;
    }
    return 0;
}

int lcompat_pci_host_open(aether_handle_t devices, const char *slot,
                          struct lkl_host_operations *ops,
                          struct lcompat_pci **out) {
    if (!devices)
        return -EACCES;
    if (active)
        return -EBUSY;
    struct lcompat_pci *pci = ucalloc(1, sizeof(*pci));
    if (!pci)
        return -ENOMEM;
    lcompat_pci_host_set_irq_interval(pci, 1000);
    pci->devices = devices;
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
        if (info.kind == AETHER_DEVICE_PCI_BRIDGE) {
            char name[sizeof("ffff:ff:ff.f")];
            pci_slot(&info, name);
            if (strlen(slot) == sizeof(name) - 1 && !memcmp(slot, name, 4) &&
                (result = add_bridge(pci, &info)) != 0)
                break;
            continue;
        }
        if (info.kind != AETHER_DEVICE_PCI_BAR)
            continue;
        char name[sizeof("ffff:ff:ff.f")];
        pci_slot(&info, name);
        if (strlen(slot) == sizeof(name) - 1 &&
            !memcmp(slot, name, sizeof(name)) &&
            (result = open_bar(pci, devices, &info)) != 0)
            break;
    }
    if (result || !pci->control) {
        lcompat_pci_host_close(pci);
        return result ? result : -ENODEV;
    }
    result = select_bridge_chain(pci);
    if (result) {
        lcompat_pci_host_close(pci);
        return result;
    }
    struct aether_kernel_info system;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &system, sizeof(system)) !=
            sizeof(system) ||
        !system.page_size) {
        lcompat_pci_host_close(pci);
        return -EINVAL;
    }
    pci->page_size = system.page_size;
    atomic_init(&pci->closing, false);
    pci->presence = aether_lkl_thread_create(watch_presence, pci);
    if (!pci->presence) {
        lcompat_pci_host_close(pci);
        return -ENOMEM;
    }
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
    ops->ioremap_wc = map_io_wc;
    ops->iounmap = unmap_io;
    ops->iomem_access = access_io;
    *out = pci;
    return 0;
}

void lcompat_pci_host_close(struct lcompat_pci *pci) {
    if (!pci)
        return;
    if (pci->presence) {
        atomic_store_explicit(&pci->closing, true, memory_order_release);
        aether_lkl_thread_join(pci->presence);
    }
    if (pci->poller) {
        atomic_store(&pci->irq, 0);
        aether_lkl_thread_join(pci->poller);
    }
    if (pci->operations)
        *pci->operations = pci->original;
    if (pci == active)
        active = NULL;
    if (pci->vmap_base)
        (void)aether_unmap(0, pci->vmap_base, pci->vmap_size);
    ufree(pci->page_cache);
    ufree(pci->extents);
    while (pci->wc_mappings)
        drop_wc_mapping(&pci->wc_mappings);
    while (pci->bars) {
        struct bar *b = pci->bars;
        pci->bars = b->next;
        if (b->mapping)
            aether_unmap(0, (uintptr_t)b->mapping, b->info.size);
        aether_destroy_handle(b->memory);
        ufree(b);
    }
    while (pci->bridges) {
        struct pci_bridge *bridge = pci->bridges;
        pci->bridges = bridge->next;
        free_bridge(bridge);
    }
    /* Closing the last BAR quiesces DMA before the backing pages are freed. */
    if (pci->ram)
        aether_destroy_handle(pci->ram);
    ufree(pci);
}
