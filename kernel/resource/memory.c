#include <kernel/memory.h>
#include <kernel/heap.h>
#include <kernel/ipc.h>
#include <kernel/page.h>
#include <arch/platform.h>

static void memory_destroy(struct resource *resource) {
    struct memory *memory = (struct memory *)resource;
    /* A fault parked on a page of this object is woken and refused rather
       than left waiting on a memory that is going away. */
    if (memory->pager != NULL) {
        atomic_store_explicit(&memory->page_closed, 1, memory_order_release);
        wait_notify(&memory->page_waiters);
        resource_put(channel_resource(memory->pager));
    }
    if (memory->backing != NULL)
        resource_put(&memory->backing->resource);
    (void)heap_free(memory->page_queued);
    (void)heap_free(memory->page_filled);
    for (size_t index = 0; index < memory->size / PAGE_SIZE; ++index) {
        /* A page that was never touched was never allocated, and giving back
         * what was never taken is not a no-op to be relied on: `page_free`
         * looks the pointer up in the allocator's descriptors. */
        if (memory->pages[index] != NULL)
            (void)page_free(memory->pages[index]);
    }
    (void)heap_free(memory->pages);
    /* The arrays this object grew out of are released here, where the object
     * itself is: until now they may have been what a mapping was reading. */
    struct memory_pages *retired = memory->retired;
    while (retired != NULL) {
        struct memory_pages *next = retired->next;
        (void)heap_free(retired->pages);
        (void)heap_free(retired);
        retired = next;
    }
}

static const struct resource_ops memory_ops = {.destroy = memory_destroy};

int memory_seal(struct memory *memory) {
    if (memory->kind != MEMORY_PAGED)
        return AETHER_DENIED;
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    int result = memory->writable_mappings != 0 ? AETHER_BUSY : AETHER_OK;
    if (result == AETHER_OK)
        memory->protections = AETHER_PROT_READ | AETHER_PROT_EXECUTE;
    spin_unlock_irqrestore(&memory->lock, flags);
    return result;
}

/* Move bytes between two memory objects through the pages array each of them
 * keeps, which is what a mapping would have pointed at anyway. */
int memory_copy(struct memory *source, uint64_t source_offset,
                struct memory *destination, uint64_t destination_offset,
                size_t length) {
    if (source == NULL || destination == NULL || length == 0 ||
        source->kind != MEMORY_PAGED || destination->kind != MEMORY_PAGED)
        return AETHER_INVALID;
    /* What the object permits, not just what the handle does: a sealed object
     * is one no mapping of it may write, and a copy that wrote it would be
     * writing what the seal was for. */
    if ((source->protections & AETHER_PROT_READ) == 0 ||
        (destination->pager == NULL &&
         (destination->protections & AETHER_PROT_WRITE) == 0))
        return AETHER_DENIED;
    if (source_offset > source->size || length > source->size - source_offset ||
        destination_offset > destination->size ||
        length > destination->size - destination_offset)
        return AETHER_INVALID;
    uint64_t first = destination_offset;
    size_t whole = length;
    while (length != 0) {
        size_t source_within = (size_t)(source_offset % PAGE_SIZE);
        size_t destination_within = (size_t)(destination_offset % PAGE_SIZE);
        size_t chunk = PAGE_SIZE - source_within;
        if (PAGE_SIZE - destination_within < chunk)
            chunk = PAGE_SIZE - destination_within;
        if (chunk > length)
            chunk = length;
        /* A page of either object that has not been touched is made real here,
         * on both sides: the copy is about to read one and write the other, and
         * neither can be done through a hole. */
        void *destination_page =
            memory_page(destination, destination_offset / PAGE_SIZE);
        void *source_page = memory_page(source, source_offset / PAGE_SIZE);
        if (destination_page == NULL || source_page == NULL)
            return AETHER_NO_MEMORY;
        memcpy((unsigned char *)destination_page + destination_within,
               (const unsigned char *)source_page + source_within, chunk);
        source_offset += chunk;
        destination_offset += chunk;
        length -= chunk;
    }
    /* A copy into a paged object is a pager filling it, and the pages the copy
     * covered are pages that have arrived: the faults asleep on them are woken
     * here, which is what lets the copy be the whole of the answer. */
    if (destination->pager != NULL) {
        size_t first_page = (size_t)(first / PAGE_SIZE);
        size_t last_page = (size_t)((first + whole - 1) / PAGE_SIZE);
        memory_supply(destination, first_page, last_page - first_page + 1);
    }
    return AETHER_OK;
}

int memory_mapping_acquire(struct memory *memory, unsigned int pages,
                           uint32_t protections) {
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    int result = AETHER_OK;
    if ((protections & memory->protections) != protections)
        result = AETHER_DENIED;
    else if (!resource_get_many(&memory->resource, pages))
        result = AETHER_LIMIT;
    else if ((protections & AETHER_PROT_WRITE) != 0)
        memory->writable_mappings += pages;
    spin_unlock_irqrestore(&memory->lock, flags);
    return result;
}

void memory_mapping_release(struct memory *memory, unsigned int pages,
                            uint32_t protections) {
    if ((protections & AETHER_PROT_WRITE) != 0) {
        uint64_t flags = spin_lock_irqsave(&memory->lock);
        memory->writable_mappings -= pages;
        spin_unlock_irqrestore(&memory->lock, flags);
    }
    resource_put_many(&memory->resource, pages);
}

bool memory_protections_valid(uint32_t protections) {
    const uint32_t valid =
        AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE;
    return (protections & ~valid) == 0 &&
           (protections & AETHER_PROT_READ) != 0 &&
           (protections & (AETHER_PROT_WRITE | AETHER_PROT_EXECUTE)) !=
               (AETHER_PROT_WRITE | AETHER_PROT_EXECUTE);
}

struct memory *memory_create(size_t size, uint32_t protections) {
    if (size == 0 || size > USER_LIMIT ||
        !memory_protections_valid(protections))
        return NULL;
    size = ALIGN_UP(size, PAGE_SIZE);
    struct memory *memory = heap_alloc(sizeof(*memory));
    if (memory == NULL)
        return NULL;
    memory->pages = heap_alloc(size / PAGE_SIZE * sizeof(*memory->pages));
    if (memory->pages == NULL) {
        (void)heap_free(memory);
        return NULL;
    }
    resource_init(&memory->resource, AETHER_MEMORY, &memory_ops);
    memory->protections = protections;
    /* The pages are recorded and not allocated. */
    for (size_t index = 0; index < size / PAGE_SIZE; ++index)
        memory->pages[index] = NULL;
    memory->size = size;
    /* The words a wait on this object's pages sleeps on. */
    memory->page_waiters.sequence = &memory->page_sequence;
    memory->page_waiters.closed = &memory->page_closed;
    return memory;
}

struct memory *memory_private(struct memory *source) {
    if (source == NULL || source->kind != MEMORY_PAGED || source->pager == NULL)
        return NULL;
    struct memory *memory = memory_create(source->size, source->protections);
    if (memory == NULL)
        return NULL;
    if (!resource_get(&source->resource)) {
        resource_put(&memory->resource);
        return NULL;
    }
    memory->backing = source;
    return memory;
}

int memory_set_pager(struct memory *memory, struct channel *pager,
                     uint64_t cookie) {
    if (memory == NULL || pager == NULL || memory->kind != MEMORY_PAGED)
        return AETHER_INVALID;
    size_t pages = memory->size / PAGE_SIZE;
    unsigned char *queued = heap_alloc(pages);
    unsigned char *filled = heap_alloc(pages);
    if (queued == NULL || filled == NULL) {
        (void)heap_free(queued);
        (void)heap_free(filled);
        return AETHER_NO_MEMORY;
    }
    for (size_t index = 0; index < pages; ++index) {
        queued[index] = 0;
        filled[index] = 0;
    }
    if (!resource_get(channel_resource(pager))) {
        (void)heap_free(queued);
        (void)heap_free(filled);
        return AETHER_LIMIT;
    }
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    if (memory->pager != NULL) {
        spin_unlock_irqrestore(&memory->lock, flags);
        resource_put(channel_resource(pager));
        (void)heap_free(queued);
        (void)heap_free(filled);
        return AETHER_BUSY;
    }
    memory->pager = pager;
    memory->pager_cookie = cookie;
    memory->page_queued = queued;
    memory->page_filled = filled;
    spin_unlock_irqrestore(&memory->lock, flags);
    return AETHER_OK;
}

bool memory_page_supplied(const struct memory *memory, size_t index) {
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return false;
    if (memory->backing != NULL)
        return memory->pages[index] != NULL ||
               memory_page_supplied(memory->backing, index);
    if (memory->pager == NULL)
        return true;
    return memory->page_filled != NULL &&
           __atomic_load_n(&memory->page_filled[index], __ATOMIC_ACQUIRE) != 0;
}

void memory_supply(struct memory *memory, size_t index, size_t count) {
    if (memory == NULL || memory->pager == NULL ||
        memory->page_filled == NULL || count == 0)
        return;
    size_t pages = memory->size / PAGE_SIZE;
    if (index >= pages)
        return;
    if (count > pages - index)
        count = pages - index;
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    for (size_t at = 0; at < count; ++at) {
        __atomic_store_n(&memory->page_filled[index + at], 1, __ATOMIC_RELEASE);
        memory->page_queued[index + at] = 0;
    }
    spin_unlock_irqrestore(&memory->lock, flags);
    /* Counted before the waiters are told: an arrival that lands while a fault
     * is registering itself is one the wait has to see and not sleep through,
     * and this is the word it reads to know. */
    atomic_fetch_add_explicit(&memory->page_sequence, 1, memory_order_release);
    wait_notify(&memory->page_waiters);
}

/* Ask the pager for a page and wait for it. */
bool memory_demand(struct memory *memory, size_t index, bool *parked) {
    if (memory != NULL && memory->backing != NULL)
        return memory_page_supplied(memory, index) ||
               memory_demand(memory->backing, index, parked);
    if (memory == NULL || memory->pager == NULL ||
        index >= memory->size / PAGE_SIZE)
        return false;
    /* Read before the page is looked for and not after: a page arriving in
     * between is then an arrival the wait below sees, and one arriving later is
     * a page already here. */
    uint64_t sequence =
        atomic_load_explicit(&memory->page_sequence, memory_order_acquire);
    if (memory_page_supplied(memory, index))
        return true;
    if (atomic_load_explicit(&memory->page_closed, memory_order_acquire))
        return false;
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    bool queued = memory->page_queued[index] != 0;
    if (!queued)
        memory->page_queued[index] = 1;
    struct channel *pager = memory->pager;
    uint64_t cookie = memory->pager_cookie;
    spin_unlock_irqrestore(&memory->lock, flags);
    if (!queued) {
        int sent = channel_send_kernel(pager, cookie, index, 0);
        if (sent != AETHER_OK) {
            /* A queue with room will be there in a moment and a closed channel
             * never will; putting the demand back is what lets the fault ask
             * again either way. */
            flags = spin_lock_irqsave(&memory->lock);
            memory->page_queued[index] = 0;
            spin_unlock_irqrestore(&memory->lock, flags);
            if (sent == AETHER_CLOSED)
                return false;
        }
    }
    struct wait_target target = {.resource = &memory->resource,
                                 .source = &memory->page_waiters,
                                 .sequence = sequence};
    uint64_t started = arch_time_ns();
    int woken =
        wait_current_preserving(&target, 1, started + UINT64_C(1000000000));
    if (woken != AETHER_OK && woken != AETHER_INTERRUPTED) {
        /* A wait this thread cannot enter -- it is already in one -- leaves
           nobody to hand the page to, and the fault is the program's. */
        return false;
    }
    if (memory_page_supplied(memory, index)) {
        /* A page that arrived as this wait was going in is a page the waker has
         * not been reached for yet. */
        if (parked != NULL && wait_current_installed()) {
            *parked = true;
            return false;
        }
        return true;
    }
    if (channel_status(pager) != AETHER_OK)
        return false;
    /* The wait ended with the page still missing. */
    uint64_t elapsed = arch_time_ns() - started;
    if (elapsed >= UINT64_C(1000000000)) {
        flags = spin_lock_irqsave(&memory->lock);
        memory->page_queued[index] = 0;
        spin_unlock_irqrestore(&memory->lock, flags);
    }
    if (parked != NULL)
        *parked = true;
    return false;
}

void *memory_page(struct memory *memory, size_t index) {
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return NULL;
    if (memory->pages[index] != NULL)
        return memory->pages[index];
    /* A device object has no holes to fill: its pages were allocated as runs
     * when the device was told where they are, and there is no page here that
     * could be made for it. */
    if (memory->kind != MEMORY_PAGED)
        return NULL;
    /* A missing file page is not a zero page. The fault path must first ask
     * its pager; copying it here keeps private writes out of the file cache. */
    if (memory->backing != NULL &&
        !memory_page_supplied(memory->backing, index))
        return NULL;
    void *page = page_alloc(0);
    if (page == NULL)
        return NULL;
    if (memory->backing != NULL && memory->backing->pages[index] != NULL)
        memcpy(page, memory->backing->pages[index], PAGE_SIZE);
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    if (memory->pages[index] == NULL) {
        memory->pages[index] = page;
        page = NULL;
    }
    spin_unlock_irqrestore(&memory->lock, flags);
    /* The other order of two faults on one page: whoever published a page
     * first owns it, and this one gives its own back. */
    if (page != NULL)
        (void)page_free(page);
    return memory->pages[index];
}

bool memory_page_present(const struct memory *memory, size_t index) {
    return memory != NULL && index < memory->size / PAGE_SIZE &&
           memory->pages[index] != NULL;
}

int memory_materialise(struct memory *memory) {
    if (memory == NULL)
        return AETHER_INVALID;
    for (size_t index = 0; index < memory->size / PAGE_SIZE; ++index)
        if (memory_page(memory, index) == NULL)
            return AETHER_NO_MEMORY;
    return AETHER_OK;
}

/* Give a memory object more room, in place. */
int memory_resize(struct memory *memory, size_t size) {
    if (memory->kind != MEMORY_PAGED)
        return AETHER_DENIED;
    if (size == 0 || size > USER_LIMIT)
        return AETHER_INVALID;
    size = ALIGN_UP(size, PAGE_SIZE);

    uint64_t flags = spin_lock_irqsave(&memory->lock);
    size_t previous = memory->size;
    spin_unlock_irqrestore(&memory->lock, flags);
    /* Only growth. */
    if (size <= previous)
        return AETHER_OK;

    size_t wanted = size / PAGE_SIZE;
    size_t had = previous / PAGE_SIZE;
    /* The replacement is built complete before anything points at it, so a
     * failure part-way through leaves the object exactly as it was: nothing has
     * been published and no name has been given to any of this. */
    void **grown = heap_alloc(wanted * sizeof(*grown));
    if (grown == NULL)
        return AETHER_LIMIT;
    for (size_t index = 0; index < had; ++index)
        grown[index] = memory->pages[index];
    /* The pages that were added are recorded and not allocated, the same as at
     * creation: growing a file to a size it is not written to should cost the
     * record of the size. */
    for (size_t index = had; index < wanted; ++index)
        grown[index] = NULL;
    struct memory_pages *parked = heap_alloc(sizeof(*parked));
    if (parked == NULL) {
        (void)heap_free(grown);
        return AETHER_LIMIT;
    }

    flags = spin_lock_irqsave(&memory->lock);
    /* Another resize of this object finished while the pages above were being
     * got. */
    if (memory->size != previous) {
        spin_unlock_irqrestore(&memory->lock, flags);
        (void)heap_free(grown);
        (void)heap_free(parked);
        return AETHER_BUSY;
    }
    parked->pages = memory->pages;
    parked->next = memory->retired;
    memory->retired = parked;
    memory->pages = grown;
    memory->size = size;
    spin_unlock_irqrestore(&memory->lock, flags);
    return AETHER_OK;
}
