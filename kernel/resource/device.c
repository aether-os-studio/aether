#include <kernel/device.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/log.h>
#include <kernel/scheduler.h>
#include <kernel/thread.h>
#include <arch/device.h>
#include <arch/mmu.h>

struct device_dma_domain {
    struct device_dma_domain *next;
    struct spinlock lock;
    const struct device_dma_ops *ops;
    void *context;
    struct memory *allocations;
    size_t limit;
    /* Pages must end at or below this physical address; 0 is no bound. */
    uint64_t physical_end;
    size_t bytes;
    size_t users;
    bool resetting;
    bool quarantined;
};

struct device {
    struct device *next;
    struct device_descriptor descriptor;
    struct spinlock lock;
    size_t users;
};

static struct device *pending_devices;
static struct device_dma_domain *domains;
static struct device **devices;
static struct aether_device_info *catalog;
static size_t device_count;
static bool discovering;
static bool published;

/* The pages the machine was found to have, which is the whole of what a bus
 * could ever be given: DMA memory is taken from the same allocator as
 * everything else, so the amount of it that can exist at once is bounded by the
 * machine and by nothing a reader of this file chooses. */
size_t device_dma_budget(void) { return page_total() * PAGE_SIZE; }

struct device_dma_domain *
device_dma_domain_create(size_t limit, const struct device_dma_ops *ops,
                         void *context) {
    if (!discovering || limit < PAGE_SIZE || ops == NULL || ops->map == NULL ||
        ops->unmap == NULL || ops->sync == NULL)
        return NULL;
    struct device_dma_domain *domain = heap_alloc(sizeof(*domain));
    if (domain != NULL) {
        domain->ops = ops;
        domain->context = context;
        domain->limit = limit;
        domain->next = domains;
        domains = domain;
    }
    return domain;
}

void device_dma_domain_bound(struct device_dma_domain *domain,
                             uint64_t physical_end) {
    if (discovering && domain != NULL)
        domain->physical_end = physical_end;
}

int device_register(const struct device_descriptor *descriptor) {
    if (!discovering)
        return AETHER_BUSY;
    if (descriptor == NULL || descriptor->info.size == 0 ||
        (descriptor->info.flags &
         ~(descriptor->info.kind == AETHER_DEVICE_NS16550
               ? AETHER_DEVICE_SERIAL_SHIFT_MASK | AETHER_DEVICE_SERIAL_WIDTH32
               : 0U)) != 0 ||
        (descriptor->flags & ~(DEVICE_EXCLUSIVE | DEVICE_WRITE_COMBINE)) != 0 ||
        (descriptor->dma_domain != NULL &&
         (descriptor->ops == NULL || descriptor->ops->quiesce == NULL ||
          descriptor->ops->resume == NULL)) ||
        descriptor->info.interrupt_count > DEVICE_IRQ_LIMIT)
        return AETHER_INVALID;
    if (descriptor->info.resource == AETHER_DEVICE_RESOURCE_MMIO) {
        /* DEVICE_LIMIT and not PHYSICAL_LIMIT: what a device window has to fit
         * is the reach of a page-table entry, not the window this kernel keeps
         * a direct map of. */
        if (!range_valid(descriptor->info.address, descriptor->info.size,
                         DEVICE_LIMIT) ||
            (descriptor->protections != AETHER_PROT_READ &&
             descriptor->protections != (AETHER_PROT_READ | AETHER_PROT_WRITE)))
            return AETHER_INVALID;
        /* A driver reaches these registers through a mapping of its own, which
         * needs nothing of the kernel -- but the kernel itself may be asked to
         * copy through the window, and it can only do that if the window is in
         * its own map. */
        if (!arch_mmu_map_device(descriptor->info.address,
                                 descriptor->info.size))
            return AETHER_NO_MEMORY;
    } else if (descriptor->info.resource == AETHER_DEVICE_RESOURCE_IOPORT) {
        if (!range_valid(descriptor->info.address, descriptor->info.size,
                         UINT64_C(65536)) ||
            descriptor->protections != 0 || descriptor->dma_domain != NULL)
            return AETHER_INVALID;
    } else if (descriptor->info.resource == AETHER_DEVICE_RESOURCE_PCI_CONFIG) {
        if (!range_valid(descriptor->info.address, descriptor->info.size,
                         PHYSICAL_LIMIT) ||
            descriptor->protections != AETHER_PROT_READ ||
            descriptor->dma_domain != NULL)
            return AETHER_INVALID;
    } else if (descriptor->info.resource ==
               AETHER_DEVICE_RESOURCE_PCI_FUNCTION_CONFIG) {
        if ((descriptor->info.kind != AETHER_DEVICE_PCI_BRIDGE &&
             descriptor->info.kind != AETHER_DEVICE_PCI_FUNCTION) ||
            descriptor->info.address != 0 ||
            descriptor->info.size != AETHER_PCI_CONFIG_SPACE_SIZE ||
            descriptor->protections != AETHER_PROT_READ ||
            descriptor->dma_domain != NULL)
            return AETHER_INVALID;
    } else {
        return AETHER_NOT_SUPPORTED;
    }
    if (device_count == UINT32_MAX ||
        device_count >= SIZE_MAX / sizeof(*catalog) ||
        device_count >= SIZE_MAX / sizeof(*devices))
        return AETHER_LIMIT;
    if (descriptor->dma_domain != NULL) {
        struct device_dma_domain *domain = domains;
        while (domain != NULL && domain != descriptor->dma_domain)
            domain = domain->next;
        if (domain == NULL)
            return AETHER_INVALID;
    }
    struct device *device = heap_alloc(sizeof(*device));
    if (device == NULL)
        return AETHER_NO_MEMORY;
    device->descriptor = *descriptor;
    if (descriptor->dma_domain != NULL && descriptor->dma_domain->ops->coherent)
        device->descriptor.info.flags |= AETHER_DEVICE_DMA_COHERENT;
    device->descriptor.info.index = (uint32_t)device_count++;
    device->next = pending_devices;
    pending_devices = device;
    return AETHER_OK;
}

static void discard_discovery(void) {
    while (pending_devices != NULL) {
        struct device *next = pending_devices->next;
        (void)heap_free(pending_devices);
        pending_devices = next;
    }
    while (domains != NULL) {
        struct device_dma_domain *next = domains->next;
        (void)heap_free(domains);
        domains = next;
    }
    (void)heap_free(devices);
    (void)heap_free(catalog);
    devices = NULL;
    catalog = NULL;
    device_count = 0;
}

int device_init(const struct boot_info *boot) {
    if (discovering || published)
        return AETHER_BUSY;
    discovering = true;
    int result = arch_device_discover(boot);
    if (result == AETHER_OK && aether_framebuffer_valid(&boot->framebuffer)) {
        const struct device_descriptor framebuffer = {
            .info = {.address = boot->framebuffer.address,
                     .size = boot->framebuffer.size,
                     .kind = AETHER_DEVICE_FRAMEBUFFER,
                     .resource = AETHER_DEVICE_RESOURCE_MMIO},
            .protections = AETHER_PROT_READ | AETHER_PROT_WRITE,
            .flags = DEVICE_EXCLUSIVE | DEVICE_WRITE_COMBINE,
        };
        result = device_register(&framebuffer);
    }
    discovering = false;
    if (result == AETHER_OK && device_count != 0) {
        devices = heap_alloc(device_count * sizeof(*devices));
        catalog = heap_alloc(device_count * sizeof(*catalog));
        if (devices == NULL || catalog == NULL)
            result = AETHER_NO_MEMORY;
    }
    if (result != AETHER_OK) {
        discard_discovery();
        return result;
    }
    for (struct device *device = pending_devices; device != NULL;
         device = device->next) {
        uint32_t index = device->descriptor.info.index;
        devices[index] = device;
        catalog[index] = device->descriptor.info;
    }
    published = true;
    return AETHER_OK;
}

const struct aether_device_info *device_catalog(size_t *size) {
    *size = device_count * sizeof(*catalog);
    return catalog;
}

struct memory *device_authority_create(void) {
    struct memory *memory = memory_create(PAGE_SIZE, AETHER_PROT_READ);
    if (memory != NULL)
        memory->kind = MEMORY_DEVICE_AUTHORITY;
    return memory;
}

static struct spinlock *device_lock(struct device *device) {
    struct device_dma_domain *domain = device->descriptor.dma_domain;
    return domain != NULL ? &domain->lock : &device->lock;
}

static bool serial_device(const struct device *device) {
    uint32_t kind = device->descriptor.info.kind;
    return kind == AETHER_DEVICE_NS16550 || kind == AETHER_DEVICE_PL011;
}

int64_t device_console_claim(struct memory *authority, struct memory *uart) {
    if (authority->kind != MEMORY_DEVICE_AUTHORITY)
        return AETHER_DENIED;
    if ((uart->kind != MEMORY_DEVICE && uart->kind != MEMORY_DEVICE_PORT) ||
        !uart->device || uart->slice_source || !serial_device(uart->device))
        return AETHER_WRONG_TYPE;
    uint64_t since = log_delegate(uart);
    return since ? (int64_t)since : AETHER_BUSY;
}

static void io_destroy(struct resource *resource) {
    struct memory *memory = (struct memory *)resource;
    struct device *device = memory->device;
    if (serial_device(device))
        log_reclaim(memory);
    struct device_dma_domain *domain = device->descriptor.dma_domain;
    (void)heap_free(memory->pages);
    struct spinlock *lock = device_lock(device);
    uint64_t flags = spin_lock_irqsave(lock);
    --device->users;
    bool last = domain != NULL && --domain->users == 0;
    if (last)
        domain->resetting = true;
    spin_unlock_irqrestore(lock, flags);
    if (!last)
        return;
    bool stopped = true;
    for (size_t index = 0; index < device_count; ++index) {
        const struct device_descriptor *member = &devices[index]->descriptor;
        if (member->dma_domain == domain && !member->ops->quiesce(member))
            stopped = false;
    }
    flags = spin_lock_irqsave(&domain->lock);
    if (stopped) {
        /* The registry goes with the device, and what it counted is recounted
         * rather than zeroed: an allocation still in it is one a program still
         * holds a handle to, so it has not been given back and its bytes are
         * still spent. */
        size_t held = 0;
        for (struct memory *bank = domain->allocations; bank != NULL;
             bank = bank->dma_next)
            held += bank->size;
        domain->allocations = NULL;
        domain->bytes = held;
    } else {
        domain->quarantined = true;
    }
    domain->resetting = false;
    spin_unlock_irqrestore(&domain->lock, flags);
    if (!stopped)
        log_printf(LOG_ERROR, "device reset failed; DMA domain quarantined");
}

/* One allocation of a device's memory, given back. */
static void dma_release_pages(void **pages, const struct dma_run *runs,
                              size_t count);

static void dma_destroy(struct resource *resource) {
    struct memory *memory = (struct memory *)resource;
    struct device_dma_domain *domain = memory->dma_domain;
    uint64_t flags = spin_lock_irqsave(&domain->lock);
    for (size_t index = 0; index < memory->dma_run_count; ++index)
        domain->ops->unmap(domain->context, memory->dma_runs[index].address,
                           (size_t)memory->dma_runs[index].length);
    domain->bytes =
        domain->bytes >= memory->size ? domain->bytes - memory->size : 0;
    struct memory **link = &domain->allocations;
    while (*link != NULL && *link != memory)
        link = &(*link)->dma_next;
    if (*link == memory)
        *link = memory->dma_next;
    spin_unlock_irqrestore(&domain->lock, flags);
    dma_release_pages(memory->pages, memory->dma_runs, memory->dma_run_count);
    (void)heap_free(memory->dma_runs);
    (void)heap_free(memory->pages);
}

static const struct resource_ops io_ops = {.destroy = io_destroy};
static const struct resource_ops dma_ops = {.destroy = dma_destroy};

struct memory *device_open(struct memory *authority, uint32_t index,
                           int *error) {
    *error = AETHER_DENIED;
    if (authority->kind != MEMORY_DEVICE_AUTHORITY)
        return NULL;
    *error = AETHER_NOT_FOUND;
    if (!published || index >= device_count)
        return NULL;
    struct device *device = devices[index];
    const struct device_descriptor *descriptor = &device->descriptor;
    struct device_dma_domain *domain = descriptor->dma_domain;
    struct spinlock *lock = device_lock(device);
    uint64_t flags = spin_lock_irqsave(lock);
    *error = AETHER_BUSY;
    if ((descriptor->flags & DEVICE_EXCLUSIVE) != 0 && device->users != 0)
        goto fail;
    if (domain != NULL && (domain->resetting || domain->quarantined)) {
        *error = domain->quarantined ? AETHER_CLOSED : AETHER_BUSY;
        goto fail;
    }
    if (descriptor->ops != NULL && descriptor->ops->present != NULL &&
        !descriptor->ops->present(descriptor)) {
        *error = AETHER_NOT_FOUND;
        goto fail;
    }
    if (descriptor->info.resource ==
        AETHER_DEVICE_RESOURCE_PCI_FUNCTION_CONFIG) {
        *error = AETHER_NOT_SUPPORTED;
        goto fail;
    }
    /* A device that was stopped when the last handle to its domain went has to
     * be started again before it can be handed over, because the marks a stop
     * leaves are the kernel's to take off: on a PCI bus they are bits in the
     * function's config header, and while they are set the function does not
     * answer for the BARs the caller is about to map. */
    if (descriptor->ops != NULL && descriptor->ops->resume != NULL &&
        !descriptor->ops->resume(descriptor)) {
        *error = AETHER_FAULT;
        goto fail;
    }
    if (device->users == SIZE_MAX ||
        (domain != NULL && domain->users == SIZE_MAX)) {
        *error = AETHER_LIMIT;
        goto fail;
    }
    *error = AETHER_NO_MEMORY;
    struct memory *memory = heap_alloc(sizeof(*memory));
    if (memory == NULL)
        goto fail;
    if (descriptor->info.resource == AETHER_DEVICE_RESOURCE_MMIO ||
        descriptor->info.resource == AETHER_DEVICE_RESOURCE_PCI_CONFIG) {
        uint64_t start = ALIGN_DOWN(descriptor->info.address, PAGE_SIZE);
        memory->size =
            (size_t)(ALIGN_UP(descriptor->info.address + descriptor->info.size,
                              PAGE_SIZE) -
                     start);
        memory->pages =
            heap_alloc(memory->size / PAGE_SIZE * sizeof(*memory->pages));
        if (memory->pages == NULL) {
            (void)heap_free(memory);
            goto fail;
        }
        for (size_t page = 0; page < memory->size / PAGE_SIZE; ++page)
            memory->pages[page] = phys_to_virt(start + page * PAGE_SIZE);
        memory->physical = start;
        memory->kind = MEMORY_DEVICE;
    } else {
        memory->size = (size_t)descriptor->info.size;
        memory->physical = descriptor->info.address;
        memory->kind = MEMORY_DEVICE_PORT;
    }
    memory->device = device;
    memory->protections = descriptor->protections;
    resource_init(&memory->resource, AETHER_MEMORY, &io_ops);
    ++device->users;
    if (domain != NULL)
        ++domain->users;
    *error = AETHER_OK;
    spin_unlock_irqrestore(lock, flags);
    return memory;
fail:
    spin_unlock_irqrestore(lock, flags);
    return NULL;
}

int device_access(struct memory *memory, bool enable) {
    if (memory == NULL || memory->kind != MEMORY_DEVICE_PORT ||
        memory->device == NULL)
        return AETHER_WRONG_TYPE;
    const struct aether_device_info *info = &memory->device->descriptor.info;
    if (info->resource != AETHER_DEVICE_RESOURCE_IOPORT ||
        info->address > UINT32_MAX || info->size > UINT32_MAX)
        return AETHER_INVALID;
    return arch_thread_io_access(thread_current(), memory,
                                 (uint32_t)info->address, (uint32_t)info->size,
                                 enable);
}

/* Probing reads config space through the authority, without opening the
 * device: opening one would start it. */
int device_irq(struct memory *authority, uint32_t index, uint32_t line,
               struct channel *channel, uint64_t cookie) {
    if (!authority || authority->kind != MEMORY_DEVICE_AUTHORITY)
        return AETHER_DENIED;
    if (!published || index >= device_count)
        return AETHER_NOT_FOUND;
    const struct device_descriptor *d = &devices[index]->descriptor;
    if (line >= d->info.interrupt_count)
        return AETHER_INVALID;
    if (!d->ops || !d->ops->route)
        return AETHER_NOT_SUPPORTED;
    return d->ops->route(d->interrupts[line], channel, cookie);
}

int device_config_read(struct memory *authority, uint32_t index,
                       uint32_t offset, uint32_t width, uint32_t *value) {
    if (authority == NULL || authority->kind != MEMORY_DEVICE_AUTHORITY)
        return AETHER_DENIED;
    if (!published || index >= device_count)
        return AETHER_NOT_FOUND;
    const struct device_descriptor *descriptor = &devices[index]->descriptor;
    if (descriptor->ops == NULL || descriptor->ops->config_read == NULL)
        return AETHER_NOT_SUPPORTED;
    return descriptor->ops->config_read(descriptor, offset, width, value);
}

/* Take the pages a DMA object is made of, in as many runs as it takes. */
static bool dma_fill_pages(struct memory *memory, size_t pages, bool one_block,
                           uint64_t end) {
    size_t filled = 0;
    size_t runs = 0;
    while (filled < pages) {
        size_t remaining = pages - filled;
        unsigned int order = 0;
        while (order < PAGE_MAX_ORDER &&
               ((size_t)1 << (order + 1)) <= (one_block ? pages : remaining))
            ++order;
        void *block = NULL;
        while (block == NULL) {
            block = page_alloc_below(order, end);
            /* A block that has to be the whole object is not split into smaller
             * ones: a caller that needs the memory in one range has asked for
             * something a machine either has or has not. */
            if (block != NULL || order == 0 || one_block)
                break;
            --order;
        }
        memory->dma_run_count = runs;
        if (block == NULL)
            return false;
        size_t count = (size_t)1 << order;
        for (size_t page = 0; page < count; ++page)
            memory->pages[filled + page] = (uint8_t *)block + page * PAGE_SIZE;
        memory->dma_runs[runs].address = 0;
        memory->dma_runs[runs].length = (uint64_t)count * PAGE_SIZE;
        ++runs;
        filled += count;
    }
    memory->dma_run_count = runs;
    return true;
}

/* Give back every run a fill got, one block at a time. */
static void dma_release_pages(void **pages, const struct dma_run *runs,
                              size_t count) {
    size_t start = 0;
    for (size_t index = 0; index < count; ++index) {
        (void)page_free(pages[start]);
        start += runs[index].length / PAGE_SIZE;
    }
}

/* `AETHER_DMA_ONE_BLOCK` and `AETHER_DMA_ANY_RUNS` are the caller's question
 * and are the protocol's, not this file's: see `aether/device.h`. */

static struct memory *dma_create(struct memory *device, size_t size,
                                 bool one_block, int *error) {
    *error = AETHER_DENIED;
    if (device->kind != MEMORY_DEVICE || device->device == NULL ||
        device->slice_source != NULL ||
        device->device->descriptor.dma_domain == NULL)
        return NULL;
    struct device_dma_domain *domain = device->device->descriptor.dma_domain;
    *error = AETHER_INVALID;
    if (size == 0 || size > domain->limit)
        return NULL;
    if (size > SIZE_MAX - PAGE_SIZE)
        return NULL;
    /* One block is rounded up to the power of two that holds it, because a
     * block is what the page allocator's orders are; what may be in several
     * runs is rounded to a page and no further, so a window whose pixels come
     * to 33 MB is 33 MB and not 64. */
    size_t allocation = ALIGN_UP(size, PAGE_SIZE);
    if (one_block) {
        size_t rounded = PAGE_SIZE;
        while (rounded < allocation) {
            if (rounded > SIZE_MAX / 2)
                return NULL;
            rounded *= 2;
        }
        allocation = rounded;
    }
    uint64_t flags = spin_lock_irqsave(&domain->lock);
    if (domain->resetting || domain->quarantined ||
        allocation > domain->limit - domain->bytes) {
        *error = domain->quarantined ? AETHER_CLOSED : AETHER_LIMIT;
        spin_unlock_irqrestore(&domain->lock, flags);
        return NULL;
    }
    *error = AETHER_NO_MEMORY;
    struct memory *memory = heap_alloc(sizeof(*memory));
    if (memory == NULL) {
        spin_unlock_irqrestore(&domain->lock, flags);
        return NULL;
    }
    /* One run per page is the worst case, and a page each is what an object
     * made of scattered pages is: the array is sized for that and is almost
     * never that long. */
    size_t pages = allocation / PAGE_SIZE;
    memory->pages = heap_alloc(pages * sizeof(*memory->pages));
    memory->dma_runs = heap_alloc(pages * sizeof(*memory->dma_runs));
    if (memory->pages == NULL || memory->dma_runs == NULL ||
        !dma_fill_pages(memory, pages, one_block,
                        domain->physical_end != 0 ? domain->physical_end
                                                  : UINT64_MAX)) {
        dma_release_pages(memory->pages, memory->dma_runs,
                          memory->dma_run_count);
        (void)heap_free(memory->dma_runs);
        (void)heap_free(memory->pages);
        (void)heap_free(memory);
        spin_unlock_irqrestore(&domain->lock, flags);
        return NULL;
    }
    memory->size = allocation;
    memory->physical = virt_to_phys(memory->pages[0]);
    /* Each run is mapped on its own, because each is a separate range of device
     * memory: a domain with an IOMMU behind it has a different address for
     * every one of them, and the identity mapping this machine has is the case
     * where they come out equal. */
    *error = AETHER_OK;
    size_t start = 0;
    for (size_t index = 0; index < memory->dma_run_count; ++index) {
        uint64_t length = memory->dma_runs[index].length;
        *error = domain->ops->map(
            domain->context, virt_to_phys(memory->pages[start]), (size_t)length,
            &memory->dma_runs[index].address);
        if (*error != AETHER_OK)
            break;
        start += length / PAGE_SIZE;
    }
    if (*error == AETHER_OK)
        memory->dma_address = memory->dma_runs[0].address;
    if (*error != AETHER_OK) {
        for (size_t index = 0; index < memory->dma_run_count; ++index) {
            if (memory->dma_runs[index].address != 0)
                domain->ops->unmap(domain->context,
                                   memory->dma_runs[index].address,
                                   (size_t)memory->dma_runs[index].length);
        }
        dma_release_pages(memory->pages, memory->dma_runs,
                          memory->dma_run_count);
        (void)heap_free(memory->dma_runs);
        (void)heap_free(memory->pages);
        (void)heap_free(memory);
        spin_unlock_irqrestore(&domain->lock, flags);
        return NULL;
    }
    memory->kind = MEMORY_DMA;
    memory->dma_domain = domain;
    memory->protections = AETHER_PROT_READ | AETHER_PROT_WRITE;
    /* The caller's reference is the only one, and the domain's list is a
     * registry of them rather than a hold on them. */
    resource_init(&memory->resource, AETHER_MEMORY, &dma_ops);
    memory->dma_next = domain->allocations;
    domain->allocations = memory;
    domain->bytes += allocation;
    spin_unlock_irqrestore(&domain->lock, flags);
    return memory;
}

struct memory *device_dma_create(struct memory *device, size_t size,
                                 int *error) {
    return dma_create(device, size, true, error);
}

struct memory *device_dma_create_runs(struct memory *device, size_t size,
                                      int *error) {
    return dma_create(device, size, false, error);
}

int device_dma_sync(struct memory *memory, size_t offset, size_t length,
                    uint32_t direction) {
    if (memory->kind != MEMORY_DMA)
        return AETHER_WRONG_TYPE;
    if (!range_valid(offset, length, memory->size) ||
        direction < AETHER_DMA_TO_DEVICE ||
        direction > AETHER_DMA_BIDIRECTIONAL)
        return AETHER_INVALID;
    struct device_dma_domain *domain = memory->dma_domain;
    /* A range that spans runs is synced a run at a time: the runs are separate
     * ranges of device memory, and a sync is about the bytes behind a device
     * address. */
    size_t start = 0;
    for (size_t index = 0; index < memory->dma_run_count && length != 0;
         ++index) {
        uint64_t run = memory->dma_runs[index].length;
        if (offset >= run) {
            offset -= (size_t)run;
            start += (size_t)run / PAGE_SIZE;
            continue;
        }
        size_t take = run - offset < length ? (size_t)(run - offset) : length;
        domain->ops->sync(domain->context,
                          (uint8_t *)memory->pages[start] + offset, take,
                          direction);
        length -= take;
        offset = 0;
        start += (size_t)run / PAGE_SIZE;
    }
    return AETHER_OK;
}

bool device_write_combine(const struct memory *memory) {
    if (memory->slice_source != NULL &&
        memory->slice_cache != AETHER_SLICE_DEFAULT)
        return memory->slice_cache == AETHER_SLICE_WRITE_COMBINE;
    if (memory->kind != MEMORY_DEVICE || memory->device == NULL)
        return false;
    return (memory->device->descriptor.flags & DEVICE_WRITE_COMBINE) != 0;
}

int device_config_access(struct memory *memory, uint32_t offset, uint32_t width,
                         uint32_t *value, bool write) {
    if (memory == NULL || memory->kind != MEMORY_DEVICE ||
        memory->device == NULL || memory->slice_source != NULL)
        return AETHER_WRONG_TYPE;
    struct device *device = memory->device;
    const struct device_descriptor *descriptor = &device->descriptor;
    if (descriptor->info.kind != AETHER_DEVICE_PCI_BAR ||
        descriptor->ops == NULL)
        return AETHER_NOT_SUPPORTED;
    if (write ? descriptor->ops->config_write == NULL
              : descriptor->ops->config_read == NULL)
        return AETHER_NOT_SUPPORTED;
    struct spinlock *lock = device_lock(device);
    uint64_t flags = spin_lock_irqsave(lock);
    struct device_dma_domain *domain = descriptor->dma_domain;
    int result;
    if (domain != NULL && (domain->resetting || domain->quarantined))
        result = domain->quarantined ? AETHER_CLOSED : AETHER_BUSY;
    else if (write)
        result =
            descriptor->ops->config_write(descriptor, offset, width, *value);
    else
        result = descriptor->ops->config_read(descriptor, offset, width, value);
    spin_unlock_irqrestore(lock, flags);
    return result;
}

int device_dma_run(struct memory *memory, uint32_t index, bool physical,
                   struct aether_dma_run *run) {
    if (memory->kind != MEMORY_DMA)
        return AETHER_WRONG_TYPE;
    if (index >= memory->dma_run_count)
        return AETHER_NOT_FOUND;
    run->length = memory->dma_runs[index].length;
    if (!physical) {
        run->address = memory->dma_runs[index].address;
        return AETHER_OK;
    }
    /* Runs are laid end to end over the pages array. */
    size_t start = 0;
    for (uint32_t before = 0; before < index; ++before)
        start += (size_t)(memory->dma_runs[before].length / PAGE_SIZE);
    run->address = virt_to_phys(memory->pages[start]);
    return AETHER_OK;
}

static void slice_destroy(struct resource *resource) {
    struct memory *memory = (struct memory *)resource;
    (void)heap_free(memory->pages);
    resource_put(&memory->slice_source->resource);
}

static const struct resource_ops slice_ops = {.destroy = slice_destroy};

struct memory *device_slice(struct memory *source, size_t offset, size_t length,
                            uint32_t protections, uint32_t cache, int *error) {
    struct aether_device_range range = {.offset = offset, .length = length};
    return device_gather(source, &range, 1, protections, cache, error);
}

struct memory *device_gather(struct memory *source,
                             const struct aether_device_range *ranges,
                             size_t count, uint32_t protections, uint32_t cache,
                             int *error) {
    *error = AETHER_WRONG_TYPE;
    if (source->kind != MEMORY_DEVICE && source->kind != MEMORY_DMA)
        return NULL;
    *error = AETHER_INVALID;
    if (!count || cache > AETHER_SLICE_WRITE_COMBINE ||
        (protections & ~source->protections) != 0 ||
        (protections & AETHER_PROT_EXECUTE) != 0)
        return NULL;
    size_t length = 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t start = ranges[i].offset, bytes = ranges[i].length;
        if (!bytes || start % PAGE_SIZE || bytes % PAGE_SIZE ||
            start > source->size || bytes > source->size - start ||
            bytes > SIZE_MAX - length)
            return NULL;
        length += bytes;
    }
    *error = AETHER_NO_MEMORY;
    struct memory *memory = heap_alloc(sizeof(*memory));
    if (memory == NULL)
        return NULL;
    memset(memory, 0, sizeof(*memory));
    memory->pages = heap_alloc(length / PAGE_SIZE * sizeof(*memory->pages));
    if (memory->pages == NULL) {
        (void)heap_free(memory);
        return NULL;
    }
    uint64_t flags = spin_lock_irqsave(&source->lock);
    size_t page = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t pages = (size_t)ranges[i].length / PAGE_SIZE;
        memcpy(memory->pages + page,
               source->pages + ranges[i].offset / PAGE_SIZE,
               pages * sizeof(*memory->pages));
        page += pages;
    }
    spin_unlock_irqrestore(&source->lock, flags);
    memory->size = length;
    memory->kind = source->kind;
    memory->device = source->kind == MEMORY_DEVICE ? source->device : NULL;
    memory->physical = virt_to_phys(memory->pages[0]);
    memory->protections = protections;
    memory->slice_cache = cache;
    if (!resource_get(&source->resource)) {
        (void)heap_free(memory->pages);
        (void)heap_free(memory);
        *error = AETHER_LIMIT;
        return NULL;
    }
    memory->slice_source = source;
    resource_init(&memory->resource, AETHER_MEMORY, &slice_ops);
    *error = AETHER_OK;
    return memory;
}
