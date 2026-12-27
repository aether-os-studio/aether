#include <kernel/memory.h>
#include <kernel/heap.h>
#include <kernel/ipc.h>
#include <kernel/page.h>
#include <kernel/address_space.h>
#include <arch/platform.h>

static size_t record_count(size_t pages, bool sparse) {
    return sparse ? (pages + MEMORY_RECORD_PAGES - 1) / MEMORY_RECORD_PAGES
                  : pages;
}

/* Called under the object lock when publishing pages. Unused chunks remain
 * absent even for very large reservations or snapshots. */
static void **page_slot(struct memory *memory, size_t index, bool create) {
    if (!memory->sparse)
        return &memory->pages[index];
    void **chunk = (void **)memory->pages[index / MEMORY_RECORD_PAGES];
    if (chunk == NULL && create) {
        chunk = heap_alloc(MEMORY_RECORD_PAGES * sizeof(*chunk));
        if (chunk != NULL)
            __atomic_store_n(&memory->pages[index / MEMORY_RECORD_PAGES], chunk,
                             __ATOMIC_RELEASE);
    }
    return chunk != NULL ? &chunk[index % MEMORY_RECORD_PAGES] : NULL;
}

bool memory_take_initramfs(struct memory *memory, uint64_t base, size_t size) {
    if (memory == NULL || size == 0 || size > memory->size ||
        memory->size - size >= PAGE_SIZE)
        return false;
    for (size_t index = 0; index < memory->size / PAGE_SIZE; ++index)
        if (page_slot(memory, index, true) == NULL)
            return false;
    if (!page_take_initramfs(base, size))
        return false;
    for (size_t index = 0; index < memory->size / PAGE_SIZE; ++index)
        *page_slot(memory, index, false) =
            phys_to_virt(base + index * PAGE_SIZE);
    return true;
}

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
    (void)heap_free(memory->page_state);
    size_t pages = memory->size / PAGE_SIZE;
    size_t stride = memory->sparse ? MEMORY_RECORD_PAGES : pages;
    for (size_t first = 0; first < pages; first += stride) {
        void **chunk =
            memory->sparse ? memory->pages[first / stride] : memory->pages;
        if (chunk == NULL)
            continue;
        for (size_t index = 0; index < MIN(stride, pages - first); ++index)
            if (chunk[index] != NULL)
                (void)page_free(chunk[index]);
        if (memory->sparse)
            (void)heap_free(chunk);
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

/* Existing owned pages can be copied without page pins or allocation. Order
 * both locks by address, including cross-copies between the same two objects.
 */
static bool copy_resident(struct memory *source, size_t source_offset,
                          struct memory *destination, size_t destination_offset,
                          size_t length) {
    struct memory *first =
        (uintptr_t)source < (uintptr_t)destination ? source : destination;
    struct memory *second = first == source ? destination : source;
    uint64_t first_flags = spin_lock_irqsave(&first->lock);
    uint64_t second_flags = 0;
    if (second != first)
        second_flags = spin_lock_irqsave(&second->lock);
    void *from = memory_page_owned(source, source_offset / PAGE_SIZE);
    void *to = memory_page_owned(destination, destination_offset / PAGE_SIZE);
    bool copied = from != NULL && to != NULL &&
                  (!destination->cow || page_references(to) == 1);
    if (copied)
        memcpy((char *)to + destination_offset % PAGE_SIZE,
               (const char *)from + source_offset % PAGE_SIZE, length);
    if (second != first)
        spin_unlock_irqrestore(&second->lock, second_flags);
    spin_unlock_irqrestore(&first->lock, first_flags);
    return copied;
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
        if (!copy_resident(source, (size_t)source_offset, destination,
                           (size_t)destination_offset, chunk)) {
            /* Hold a page reference across the destination allocation. A COW
             * replacement may otherwise retire the source page during the copy.
             */
            size_t source_index = (size_t)(source_offset / PAGE_SIZE);
            struct memory *owner = source;
            void *source_page;
            for (;;) {
                if (memory_page_read(owner, source_index) == NULL)
                    return AETHER_NO_MEMORY;
                uint64_t flags = spin_lock_irqsave(&owner->lock);
                source_page = memory_page_owned(owner, source_index);
                struct memory *backing = owner->backing;
                bool retained = source_page != NULL && page_retain(source_page);
                spin_unlock_irqrestore(&owner->lock, flags);
                if (retained)
                    break;
                if (source_page != NULL)
                    return AETHER_LIMIT;
                if (backing != NULL)
                    owner = backing;
            }
            int result = memory_write_fragment(
                destination, (size_t)(destination_offset / PAGE_SIZE),
                destination_within,
                (const unsigned char *)source_page + source_within, chunk);
            (void)page_free(source_page);
            if (result != AETHER_OK)
                return result;
        }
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

/* An object may be both writable and executable: a JIT writes code through one
 * shared mapping and runs it through another. */
bool memory_protections_valid(uint32_t protections) {
    const uint32_t valid =
        AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE;
    return (protections & ~valid) == 0 && (protections & AETHER_PROT_READ) != 0;
}

struct memory *memory_create(size_t size, uint32_t protections) {
    if (size == 0 || size > USER_LIMIT ||
        !memory_protections_valid(protections))
        return NULL;
    size = ALIGN_UP(size, PAGE_SIZE);
    struct memory *memory = heap_alloc(sizeof(*memory));
    if (memory == NULL)
        return NULL;
    memory->sparse = size / PAGE_SIZE > MEMORY_RECORD_PAGES;
    size_t records = record_count(size / PAGE_SIZE, memory->sparse);
    memory->pages = heap_alloc(records * sizeof(*memory->pages));
    if (memory->pages == NULL) {
        (void)heap_free(memory);
        return NULL;
    }
    resource_init(&memory->resource, AETHER_MEMORY, &memory_ops);
    memory->protections = protections;
    memory->size = size;
    /* The words a wait on this object's pages sleeps on. */
    memory->page_waiters.sequence = &memory->page_sequence;
    memory->page_waiters.closed = &memory->page_closed;
    memory->page_waiters.registered = NULL;
    return memory;
}

struct memory *memory_create_anonymous(size_t size) {
    struct memory *memory =
        memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory != NULL) {
        memory->private_anonymous = true;
        memory->protections |= AETHER_PROT_EXECUTE;
    }
    return memory;
}

struct memory *memory_private(struct memory *source) {
    if (source == NULL || source->kind != MEMORY_PAGED ||
        (source->pager == NULL && !source->cow && !source->clone_shared &&
         (source->protections & AETHER_PROT_WRITE) != 0))
        return NULL;
    if (source->cow && source->pager == NULL &&
        (source->protections & AETHER_PROT_WRITE) != 0)
        return memory_snapshot(source);
    /* Borrow backing pages until the private view writes to them. Shared
     * memory keeps those pages across forks, and pager objects supply them
     * on demand. */
    struct memory *memory =
        memory_create(source->size, source->protections | AETHER_PROT_WRITE);
    if (memory == NULL)
        return NULL;
    if (!resource_get(&source->resource)) {
        resource_put(&memory->resource);
        return NULL;
    }
    memory->backing = source;
    memory->cow = true;
    return memory;
}

struct memory *memory_snapshot(struct memory *source) {
    if (source == NULL || source->kind != MEMORY_PAGED || source->pager != NULL)
        return NULL;
    struct memory *copy =
        source->private_anonymous
            ? memory_create_anonymous(source->size)
            : memory_create(source->size, source->protections);
    if (copy == NULL)
        return NULL;
    copy->private_anonymous = source->private_anonymous;
    copy->cow = true;
    uint64_t flags = spin_lock_irqsave(&source->lock);
    /* A concurrent MAP_SHARED can promote an object after the clone's
     * initial test. A live close notification needs a stable shared page. */
    if (source->futex_guards) {
        spin_unlock_irqrestore(&source->lock, flags);
        resource_put(&copy->resource);
        return NULL;
    }
    bool valid = source->size == copy->size;
    if (valid && source->backing != NULL) {
        valid = resource_get(&source->backing->resource);
        if (valid)
            copy->backing = source->backing;
    }
    for (size_t index = 0; valid && index < source->size / PAGE_SIZE; ++index) {
        if (source->sparse &&
            source->pages[index / MEMORY_RECORD_PAGES] == NULL) {
            index += MEMORY_RECORD_PAGES - 1;
            continue;
        }
        void *page = memory_page_owned(source, index);
        if (page != NULL) {
            void **slot = page_slot(copy, index, true);
            valid = slot != NULL && page_retain(page);
            if (valid)
                *slot = page;
        }
    }
    atomic_store_explicit(&source->cow, true, memory_order_release);
    bool refresh = source->writable_translations || source->cow_refreshes != 0;
    source->writable_translations = false;
    if (refresh)
        ++source->cow_refreshes;
    spin_unlock_irqrestore(&source->lock, flags);
    /* Revoke writable translations before the child can run. Retained pages
     * remain live even if constructing a later mapping fails. */
    if (refresh) {
        address_space_memory_refresh(source, 0, 0);
        flags = spin_lock_irqsave(&source->lock);
        --source->cow_refreshes;
        spin_unlock_irqrestore(&source->lock, flags);
    }
    if (!valid) {
        resource_put(&copy->resource);
        return NULL;
    }
    return copy;
}

struct memory *memory_view(struct memory *source, size_t source_offset,
                           size_t file_size, size_t total, size_t prefix,
                           uint32_t protections) {
    if (source == NULL || source->kind != MEMORY_PAGED ||
        (source->protections & AETHER_PROT_WRITE) != 0 ||
        source->pager != NULL || source->backing != NULL ||
        source_offset > source->size ||
        file_size > source->size - source_offset || prefix >= PAGE_SIZE ||
        prefix > total || file_size > total - prefix ||
        !memory_protections_valid(protections))
        return NULL;
    struct memory *view = memory_create(total, protections);
    if (view == NULL)
        return NULL;
    view->cow = (protections & AETHER_PROT_WRITE) != 0;
    for (size_t at = 0; at < prefix + file_size; at += PAGE_SIZE) {
        size_t begin = MAX(at, prefix);
        size_t end = MIN(at + PAGE_SIZE, prefix + file_size);
        if (end <= begin)
            continue;
        void **slot = page_slot(view, at / PAGE_SIZE, true);
        if (slot == NULL)
            goto failed;
        size_t offset = source_offset + begin - prefix;
        /* Borrow complete pages only. Prefix/tail pages must not disclose
         * another archive entry or bytes outside the ELF segment. */
        if (begin == at && end - begin == PAGE_SIZE &&
            offset % PAGE_SIZE == 0) {
            void *page = memory_page_read(source, offset / PAGE_SIZE);
            if (page == NULL || !page_retain(page))
                goto failed;
            *slot = page;
        } else {
            unsigned char *page = page_alloc(0);
            if (page == NULL)
                goto failed;
            *slot = page;
            for (size_t copied = 0; copied < end - begin;) {
                size_t from = offset + copied;
                size_t take =
                    MIN(end - begin - copied, PAGE_SIZE - from % PAGE_SIZE);
                const unsigned char *data =
                    memory_page_read(source, from / PAGE_SIZE);
                if (data == NULL)
                    goto failed;
                memcpy(page + begin - at + copied, data + from % PAGE_SIZE,
                       take);
                copied += take;
            }
        }
    }
    return view;
failed:
    resource_put(&view->resource);
    return NULL;
}

int memory_set_pager(struct memory *memory, struct channel *pager,
                     uint64_t cookie) {
    if (memory == NULL || pager == NULL || memory->kind != MEMORY_PAGED)
        return AETHER_INVALID;
    size_t bytes = (memory->size / PAGE_SIZE + 3) / 4;
    unsigned char *state = heap_alloc(bytes);
    if (state == NULL)
        return AETHER_NO_MEMORY;
    if (!resource_get(channel_resource(pager))) {
        (void)heap_free(state);
        return AETHER_LIMIT;
    }
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    if (memory->pager != NULL || memory->futex_guards) {
        spin_unlock_irqrestore(&memory->lock, flags);
        resource_put(channel_resource(pager));
        (void)heap_free(state);
        return AETHER_BUSY;
    }
    memory->page_state = state;
    memory->pager_cookie = cookie;
    memory->pager = pager;
    spin_unlock_irqrestore(&memory->lock, flags);
    return AETHER_OK;
}

enum pager_page_state { PAGER_QUEUED = 1, PAGER_FILLED = 2 };

static bool pager_page_has(const struct memory *memory, size_t index,
                           enum pager_page_state state) {
    const unsigned int shift = 2 * (index % 4);
    return (__atomic_load_n(&memory->page_state[index / 4], __ATOMIC_ACQUIRE) &
            ((unsigned int)state << shift)) != 0;
}

/* All changes hold the memory lock. Readers can check readiness unlocked. */
static void pager_page_update(struct memory *memory, size_t index,
                              unsigned int set, unsigned int clear) {
    const unsigned int shift = 2 * (index % 4);
    unsigned char *byte = &memory->page_state[index / 4];
    unsigned int value = __atomic_load_n(byte, __ATOMIC_RELAXED);
    value = (value & ~(clear << shift)) | (set << shift);
    __atomic_store_n(byte, (unsigned char)value, __ATOMIC_RELEASE);
}

bool memory_page_supplied(const struct memory *memory, size_t index) {
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return false;
    if (memory->backing != NULL)
        return memory_page_owned(memory, index) != NULL ||
               memory_page_supplied(memory->backing, index);
    if (memory->pager == NULL)
        return true;
    return pager_page_has(memory, index, PAGER_FILLED);
}

void memory_supply(struct memory *memory, size_t index, size_t count) {
    if (memory == NULL || memory->pager == NULL || count == 0)
        return;
    size_t pages = memory->size / PAGE_SIZE;
    if (index >= pages)
        return;
    if (count > pages - index)
        count = pages - index;
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    for (size_t at = 0; at < count; ++at)
        pager_page_update(memory, index + at, PAGER_FILLED, PAGER_QUEUED);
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
    bool queued = pager_page_has(memory, index, PAGER_QUEUED);
    if (!queued)
        pager_page_update(memory, index, PAGER_QUEUED, 0);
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
            pager_page_update(memory, index, 0, PAGER_QUEUED);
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
        pager_page_update(memory, index, 0, PAGER_QUEUED);
        spin_unlock_irqrestore(&memory->lock, flags);
    }
    if (parked != NULL)
        *parked = true;
    return false;
}

void *memory_page_peek(struct memory *memory, size_t index) {
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return NULL;
    void *page = memory_page_owned(memory, index);
    if (page != NULL)
        return page;
    return memory->backing != NULL ? memory_page_peek(memory->backing, index)
                                   : NULL;
}

uint32_t memory_page_protections(struct memory *memory, size_t index,
                                 uint32_t protections) {
    void *page = memory_page_owned(memory, index);
    if (memory->cow && (page == NULL || page_references(page) > 1))
        protections &= ~(uint32_t)AETHER_PROT_WRITE;
    return protections;
}

void *memory_page_read(struct memory *memory, size_t index) {
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return NULL;
    void *page = memory_page_owned(memory, index);
    if (page != NULL)
        return page;
    if (memory->backing != NULL) {
        if (!memory_page_supplied(memory->backing, index))
            return NULL;
        return memory_page_read(memory->backing, index);
    }
    return memory_page(memory, index);
}

size_t memory_take_private_pages(struct memory *memory, size_t first,
                                 size_t pages, void **retired, size_t capacity,
                                 size_t *count) {
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    size_t end = first + pages;
    if (memory->private_anonymous ||
        (!memory->clone_shared && memory->cow && memory->backing != NULL)) {
        size_t index = first;
        while (index < end && *count < capacity) {
            void **slot = page_slot(memory, index, false);
            if (slot == NULL) {
                index += MEMORY_RECORD_PAGES - index % MEMORY_RECORD_PAGES;
                continue;
            }
            if (*slot != NULL) {
                retired[(*count)++] = *slot;
                __atomic_store_n(slot, NULL, __ATOMIC_RELEASE);
            }
            ++index;
        }
        end = MIN(index, end);
    }
    spin_unlock_irqrestore(&memory->lock, flags);
    return end - first;
}

void *memory_page(struct memory *memory, size_t index) {
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return NULL;
    void *present = memory_page_owned(memory, index);
    if (present != NULL && (!memory->cow || page_references(present) == 1))
        return present;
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
    uint64_t flags = spin_lock_irqsave(&memory->lock);
    void **slot = page_slot(memory, index, true);
    if (slot == NULL) {
        spin_unlock_irqrestore(&memory->lock, flags);
        (void)page_free(page);
        return NULL;
    }
    void *retired = *slot;
    if (retired == NULL || (memory->cow && page_references(retired) > 1)) {
        const void *source = memory_page_peek(memory, index);
        if (source != NULL)
            memcpy(page, source, PAGE_SIZE);
        __atomic_store_n(slot, page, __ATOMIC_RELEASE);
        page = NULL;
    } else {
        retired = NULL;
    }
    spin_unlock_irqrestore(&memory->lock, flags);
    if (page == NULL && memory->cow &&
        (retired != NULL || memory->backing != NULL))
        address_space_memory_refresh(memory, index, 1);
    /* Existing aliases and their TLB entries must stop naming the old page
     * before this object's reference can be released. */
    if (retired != NULL)
        (void)page_free(retired);
    /* The other order of two faults on one page: whoever published a page
     * first owns it, and this one gives its own back. */
    if (page != NULL)
        (void)page_free(page);
    return memory_page_owned(memory, index);
}

int memory_read_fragment(struct memory *memory, size_t index, size_t offset,
                         void *destination, size_t length) {
    if (offset >= PAGE_SIZE || length > PAGE_SIZE - offset)
        return AETHER_INVALID;
    for (;;) {
        if (memory_page_read(memory, index) == NULL)
            return AETHER_NO_MEMORY;
        uint64_t flags = spin_lock_irqsave(&memory->lock);
        const void *page = memory_page_owned(memory, index);
        struct memory *backing = memory->backing;
        if (page != NULL)
            memcpy(destination, (const char *)page + offset, length);
        spin_unlock_irqrestore(&memory->lock, flags);
        if (page != NULL)
            return AETHER_OK;
        if (backing != NULL)
            memory = backing;
    }
}

int memory_write_fragment(struct memory *memory, size_t index, size_t offset,
                          const void *source, size_t length) {
    if (offset >= PAGE_SIZE || length > PAGE_SIZE - offset)
        return AETHER_INVALID;
    if (memory == NULL || index >= memory->size / PAGE_SIZE)
        return AETHER_NO_MEMORY;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&memory->lock);
        void *page = memory_page_owned(memory, index);
        bool writable =
            page != NULL && (!memory->cow || page_references(page) == 1);
        if (writable)
            memcpy((char *)page + offset, source, length);
        spin_unlock_irqrestore(&memory->lock, flags);
        if (writable)
            return AETHER_OK;
        if (memory_page(memory, index) == NULL)
            return AETHER_NO_MEMORY;
    }
}

bool memory_page_present(const struct memory *memory, size_t index) {
    return memory != NULL && index < memory->size / PAGE_SIZE &&
           memory_page_owned(memory, index) != NULL;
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

    size_t wanted = record_count(size / PAGE_SIZE, memory->sparse);
    size_t had = record_count(previous / PAGE_SIZE, memory->sparse);
    /* The replacement is built complete before anything points at it, so a
     * failure part-way through leaves the object exactly as it was: nothing has
     * been published and no name has been given to any of this. */
    void **grown = heap_alloc(wanted * sizeof(*grown));
    if (grown == NULL)
        return AETHER_LIMIT;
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
    for (size_t index = 0; index < had; ++index)
        grown[index] = memory->pages[index];
    parked->pages = memory->pages;
    parked->next = memory->retired;
    memory->retired = parked;
    __atomic_store_n(&memory->pages, grown, __ATOMIC_RELEASE);
    memory->size = size;
    spin_unlock_irqrestore(&memory->lock, flags);
    return AETHER_OK;
}
