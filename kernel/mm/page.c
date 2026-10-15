#include <kernel/page.h>
#include <kernel/spinlock.h>

#define PAGE_INDEX_NONE UINT32_MAX

enum page_state { PAGE_RESERVED, PAGE_FREE, PAGE_ALLOCATED };

struct page_descriptor {
    uint32_t next;
    uint32_t previous;
    uint16_t order;
    uint16_t state;
};

struct page_bank {
    uint64_t base;
    uint32_t count;
    struct page_descriptor *pages;
    uint32_t free[PAGE_MAX_ORDER + 1];
};

static struct page_bank banks[BOOT_MAX_REGIONS];
static size_t bank_count;
static size_t total_pages;
static size_t free_pages;
static struct spinlock page_lock;
static bool initialized;

static bool overlaps(uint64_t base, uint64_t size, struct boot_region region) {
    return size != 0 && region.size != 0 && base < region.base + region.size &&
           region.base < base + size;
}

static bool region_valid(struct boot_region region) {
    return range_valid(region.base, region.size, PHYSICAL_LIMIT);
}

static uint64_t skip_reserved(const struct boot_info *info,
                              struct boot_region image,
                              struct boot_region metadata, uint64_t base,
                              uint64_t size) {
    uint64_t next = base;
    struct boot_region firmware = {info->firmware.base, info->firmware.size};
    if (overlaps(base, size, image))
        next = MAX(next, image.base + image.size);
    if (overlaps(base, size, firmware))
        next = MAX(next, firmware.base + firmware.size);
    if (overlaps(base, size, info->initramfs))
        next = MAX(next, info->initramfs.base + info->initramfs.size);
    if (overlaps(base, size, metadata))
        next = MAX(next, metadata.base + metadata.size);
    for (size_t index = 0; index < info->reserved_count; ++index) {
        if (overlaps(base, size, info->reserved[index]))
            next = MAX(next,
                       info->reserved[index].base + info->reserved[index].size);
    }
    return ALIGN_UP(next, PAGE_SIZE);
}

static void list_insert(struct page_bank *bank, uint32_t index,
                        unsigned int order) {
    struct page_descriptor *page = &bank->pages[index];
    uint32_t first = bank->free[order];
    *page = (struct page_descriptor){first, PAGE_INDEX_NONE, (uint16_t)order,
                                     PAGE_FREE};
    if (first != PAGE_INDEX_NONE)
        bank->pages[first].previous = index;
    bank->free[order] = index;
}

static void list_remove(struct page_bank *bank, uint32_t index) {
    struct page_descriptor *page = &bank->pages[index];
    if (page->previous == PAGE_INDEX_NONE)
        bank->free[page->order] = page->next;
    else
        bank->pages[page->previous].next = page->next;
    if (page->next != PAGE_INDEX_NONE)
        bank->pages[page->next].previous = page->previous;
    page->state = PAGE_RESERVED;
}

static void release_block(struct page_bank *bank, uint32_t index,
                          unsigned int order) {
    while (order < PAGE_MAX_ORDER) {
        uint64_t first_frame = bank->base / PAGE_SIZE;
        uint64_t buddy_frame = (first_frame + index) ^ (UINT64_C(1) << order);
        if (buddy_frame < first_frame ||
            buddy_frame - first_frame >= bank->count)
            break;
        uint32_t buddy = (uint32_t)(buddy_frame - first_frame);
        if (buddy >= bank->count || bank->pages[buddy].state != PAGE_FREE ||
            bank->pages[buddy].order != order)
            break;
        list_remove(bank, buddy);
        index = MIN(index, buddy);
        ++order;
    }
    list_insert(bank, index, order);
}

bool page_init(const struct boot_info *info, struct boot_region kernel_image) {
    if (initialized || info == NULL || info->memory_count == 0 ||
        info->memory_count > BOOT_MAX_REGIONS ||
        info->reserved_count > BOOT_MAX_REGIONS ||
        !region_valid(kernel_image) ||
        !region_valid(
            (struct boot_region){info->firmware.base, info->firmware.size}) ||
        !region_valid(info->initramfs))
        return false;
    if (info->initramfs.size != 0) {
        bool contained = false;
        for (size_t index = 0; index < info->memory_count; ++index) {
            struct boot_region region = info->memory[index];
            if (info->initramfs.base >= region.base &&
                range_valid(info->initramfs.base - region.base,
                            info->initramfs.size, region.size))
                contained = true;
        }
        if (!contained ||
            overlaps(info->initramfs.base, info->initramfs.size,
                     kernel_image) ||
            overlaps(
                info->initramfs.base, info->initramfs.size,
                (struct boot_region){info->firmware.base, info->firmware.size}))
            return false;
    }
    for (size_t index = 0; index < info->reserved_count; ++index) {
        if (!region_valid(info->reserved[index]))
            return false;
    }
    bank_count = 0;
    size_t descriptor_count = 0;
    for (size_t index = 0; index < info->memory_count; ++index) {
        struct boot_region region = info->memory[index];
        if (!region_valid(region))
            return false;
        for (size_t other = 0; other < index; ++other) {
            if (overlaps(region.base, region.size, info->memory[other]))
                return false;
        }
        uint64_t base = ALIGN_UP(region.base, PAGE_SIZE);
        uint64_t end = ALIGN_DOWN(region.base + region.size, PAGE_SIZE);
        if (end <= base)
            continue;
        uint64_t count = (end - base) / PAGE_SIZE;
        if (count > UINT32_MAX ||
            count >
                SIZE_MAX / sizeof(struct page_descriptor) - descriptor_count)
            return false;
        struct page_bank *bank = &banks[bank_count++];
        bank->base = base;
        bank->count = (uint32_t)count;
        for (size_t order = 0; order < ARRAY_SIZE(bank->free); ++order)
            bank->free[order] = PAGE_INDEX_NONE;
        descriptor_count += (size_t)count;
    }
    if (descriptor_count == 0)
        return false;
    struct boot_region metadata = {
        0,
        ALIGN_UP(descriptor_count * sizeof(struct page_descriptor), PAGE_SIZE)};
    bool found = false;
    for (size_t bank_index = 0; bank_index < bank_count && !found;
         ++bank_index) {
        const struct page_bank *bank = &banks[bank_index];
        uint64_t end = bank->base + (uint64_t)bank->count * PAGE_SIZE;
        for (uint64_t candidate = bank->base;
             range_valid(candidate, metadata.size, end);) {
            uint64_t next =
                skip_reserved(info, kernel_image, (struct boot_region){0},
                              candidate, metadata.size);
            if (next == candidate) {
                metadata.base = candidate;
                found = true;
                break;
            }
            candidate = next;
        }
    }
    if (!found)
        return false;
    struct page_descriptor *descriptors = phys_to_virt(metadata.base);
    memset(descriptors, 0, (size_t)metadata.size);
    free_pages = 0;
    for (size_t bank_index = 0; bank_index < bank_count; ++bank_index) {
        struct page_bank *bank = &banks[bank_index];
        bank->pages = descriptors;
        descriptors += bank->count;
        for (uint32_t index = 0; index < bank->count; ++index) {
            uint64_t physical = bank->base + (uint64_t)index * PAGE_SIZE;
            if (skip_reserved(info, kernel_image, metadata, physical,
                              PAGE_SIZE) == physical) {
                release_block(bank, index, 0);
                ++free_pages;
            }
        }
    }
    /* Every page that was just released is a page the allocator starts with, so
     * the total is the free count read once, here, before anything has had a
     * chance to allocate. */
    total_pages = free_pages;
    initialized = true;
    return true;
}

void *page_alloc(unsigned int order) {
    if (!initialized || order > PAGE_MAX_ORDER)
        return NULL;
    uint64_t flags = spin_lock_irqsave(&page_lock);
    for (size_t bank_index = 0; bank_index < bank_count; ++bank_index) {
        struct page_bank *bank = &banks[bank_index];
        unsigned int available = order;
        while (available <= PAGE_MAX_ORDER &&
               bank->free[available] == PAGE_INDEX_NONE)
            ++available;
        if (available > PAGE_MAX_ORDER)
            continue;
        uint32_t index = bank->free[available];
        list_remove(bank, index);
        while (available > order) {
            --available;
            list_insert(bank, index + (1U << available), available);
        }
        bank->pages[index].state = PAGE_ALLOCATED;
        bank->pages[index].order = (uint16_t)order;
        free_pages -= (size_t)1 << order;
        void *allocation =
            phys_to_virt(bank->base + (uint64_t)index * PAGE_SIZE);
        spin_unlock_irqrestore(&page_lock, flags);
        memset(allocation, 0, (size_t)PAGE_SIZE << order);
        return allocation;
    }
    spin_unlock_irqrestore(&page_lock, flags);
    return NULL;
}

static struct page_bank *allocation_bank(const void *allocation,
                                         uint32_t *index) {
    uint64_t physical = virt_to_phys(allocation);
    if ((physical & (PAGE_SIZE - 1)) != 0)
        return NULL;
    for (size_t bank_index = 0; bank_index < bank_count; ++bank_index) {
        struct page_bank *bank = &banks[bank_index];
        if (physical < bank->base ||
            (physical - bank->base) / PAGE_SIZE >= bank->count)
            continue;
        *index = (uint32_t)((physical - bank->base) / PAGE_SIZE);
        return bank->pages[*index].state == PAGE_ALLOCATED ? bank : NULL;
    }
    return NULL;
}

bool page_free(void *allocation) {
    if (!initialized || allocation == NULL)
        return false;
    uint64_t flags = spin_lock_irqsave(&page_lock);
    uint32_t index;
    struct page_bank *bank = allocation_bank(allocation, &index);
    if (bank == NULL) {
        spin_unlock_irqrestore(&page_lock, flags);
        return false;
    }
    unsigned int order = bank->pages[index].order;
    bank->pages[index].state = PAGE_RESERVED;
    free_pages += (size_t)1 << order;
    release_block(bank, index, order);
    spin_unlock_irqrestore(&page_lock, flags);
    return true;
}

size_t page_available(void) {
    uint64_t flags = spin_lock_irqsave(&page_lock);
    size_t available = free_pages;
    spin_unlock_irqrestore(&page_lock, flags);
    return available;
}

/* How much memory there is in all. */
size_t page_total(void) { return total_pages; }

size_t page_allocation_size(const void *allocation) {
    if (!initialized || allocation == NULL)
        return 0;
    uint64_t flags = spin_lock_irqsave(&page_lock);
    uint32_t index;
    struct page_bank *bank = allocation_bank(allocation, &index);
    size_t size =
        bank != NULL ? (size_t)PAGE_SIZE << bank->pages[index].order : 0;
    spin_unlock_irqrestore(&page_lock, flags);
    return size;
}
