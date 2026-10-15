#include <kernel/clone.h>
#include <kernel/heap.h>
#include <kernel/memory.h>
#include <arch/platform.h>

struct resource_clone_entry {
    struct resource_clone_entry *next;
    struct resource *source;
    struct resource *replacement;
};

static size_t bucket_for(const struct resource *resource) {
    uintptr_t value = (uintptr_t)resource;
    return ((value >> 4) ^ (value >> 12)) & (RESOURCE_CLONE_BUCKETS - 1);
}

static struct resource *find(struct resource_clone *clone,
                             struct resource *source) {
    for (struct resource_clone_entry *entry =
             clone->buckets[bucket_for(source)];
         entry != NULL; entry = entry->next)
        if (entry->source == source)
            return entry->replacement;
    return NULL;
}

int resource_clone_bind(struct resource_clone *clone, struct resource *source,
                        struct resource *replacement) {
    if (clone == NULL || source == NULL || replacement == NULL ||
        source->type != replacement->type)
        return AETHER_INVALID;
    struct resource *existing = find(clone, source);
    if (existing != NULL)
        return existing == replacement ? AETHER_OK : AETHER_EXISTS;
    struct resource_clone_entry *entry = heap_alloc(sizeof(*entry));
    if (entry == NULL)
        return AETHER_NO_MEMORY;
    if (!resource_get(source)) {
        (void)heap_free(entry);
        return AETHER_CLOSED;
    }
    if (!resource_get(replacement)) {
        resource_put(source);
        (void)heap_free(entry);
        return AETHER_CLOSED;
    }
    size_t bucket = bucket_for(source);
    *entry = (struct resource_clone_entry){clone->buckets[bucket], source,
                                           replacement};
    clone->buckets[bucket] = entry;
    return AETHER_OK;
}

int resource_clone_resolve(struct resource_clone *clone,
                           struct resource *source,
                           struct resource **replacement) {
    if (clone == NULL || source == NULL || replacement == NULL)
        return AETHER_INVALID;
    *replacement = find(clone, source);
    if (*replacement != NULL)
        return AETHER_OK;
    struct resource *copy = source;
    if (source->type == AETHER_MEMORY) {
        struct memory *memory = (struct memory *)source;
        uint64_t flags = spin_lock_irqsave(&memory->lock);
        uint32_t protections = memory->protections;
        bool paged = memory->kind == MEMORY_PAGED;
        bool shared = memory->clone_shared;
        spin_unlock_irqrestore(&memory->lock, flags);
        /* A memory object that is not a set of pages is memory the kernel does
         * not own and cannot make a second copy of: a device's registers, or
         * the buffer a device is reading out of, which is physically where it
         * is and stays there. */
        if (paged && !shared && (protections & AETHER_PROT_WRITE) != 0) {
            /* Direct writable pager objects belong to their supplier. A
             * client that needs a private snapshot maps AETHER_MAP_PRIVATE. */
            if (memory->pager != NULL)
                return AETHER_NOT_SUPPORTED;
            struct memory *created = memory_create(memory->size, protections);
            if (created == NULL)
                return AETHER_NO_MEMORY;
            created->private_anonymous = memory->private_anonymous;
            if (memory->backing != NULL) {
                if (!resource_get(&memory->backing->resource)) {
                    resource_put(&created->resource);
                    return AETHER_LIMIT;
                }
                created->backing = memory->backing;
            }
            /* A page the parent has not touched has nothing to copy and no page
             * to copy it into: the copy is hole for hole, and the child makes
             * its own page the first time it writes one. */
            for (size_t index = 0; index < memory->size / PAGE_SIZE; ++index) {
                void *source_page = memory->pages[index];
                if (source_page == NULL)
                    continue;
                void *page = memory_page(created, index);
                if (page == NULL) {
                    resource_put(&created->resource);
                    return AETHER_NO_MEMORY;
                }
                memcpy(page, source_page, PAGE_SIZE);
            }
            copy = &created->resource;
        }
    }
    int result = resource_clone_bind(clone, source, copy);
    if (copy != source)
        resource_put(copy);
    if (result == AETHER_OK)
        *replacement = copy;
    return result;
}

void resource_clone_dispose(struct resource_clone *clone) {
    for (size_t bucket = 0; bucket < RESOURCE_CLONE_BUCKETS; ++bucket) {
        struct resource_clone_entry *entry = clone->buckets[bucket];
        clone->buckets[bucket] = NULL;
        while (entry != NULL) {
            struct resource_clone_entry *next = entry->next;
            resource_put(entry->source);
            resource_put(entry->replacement);
            (void)heap_free(entry);
            entry = next;
        }
    }
}
