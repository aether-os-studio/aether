#include "cache.h"
#include <aether/hashmap.h>
#include <aether/string.h>
#include <aether/umalloc.h>

struct cache_entry {
    struct cache_entry *previous, *next;
    uint64_t block;
    size_t references;
    bool resident;
    uint8_t bytes[BLOCK_CACHE_BLOCK_SIZE];
};

struct cached_read {
    struct cached_read *next;
    struct block_device *device;
    struct cache_entry *entry;
    uint64_t block, generation;
    void *context;
    block_device_complete complete;
};

struct block_cache {
    struct uhashmap entries;
    struct cache_entry *newest, *oldest;
    struct cached_read *head, *tail;
    size_t bytes;
    uint64_t generation;
};

/* All access belongs to the block server's event loop. In particular cached
 * completions are deferred to poll, just like device completions. */
static void unlink_entry(struct block_cache *cache, struct cache_entry *entry) {
    if (entry->previous != NULL)
        entry->previous->next = entry->next;
    else
        cache->newest = entry->next;
    if (entry->next != NULL)
        entry->next->previous = entry->previous;
    else
        cache->oldest = entry->previous;
}

static void make_newest(struct block_cache *cache, struct cache_entry *entry) {
    entry->previous = NULL;
    entry->next = cache->newest;
    if (cache->newest != NULL)
        cache->newest->previous = entry;
    else
        cache->oldest = entry;
    cache->newest = entry;
}

static void free_entry(struct block_cache *cache, struct cache_entry *entry) {
    cache->bytes -= sizeof(*entry);
    ufree(entry);
}

static void invalidate(struct block_cache *cache, uint64_t block) {
    struct cache_entry *entry = uhashmap_remove(&cache->entries, block);
    if (entry == NULL)
        return;
    unlink_entry(cache, entry);
    entry->resident = false;
    /* A read accepted before a write keeps its immutable snapshot until its
     * callback returns; it never refers to a recycled or overwritten entry. */
    if (entry->references == 0)
        free_entry(cache, entry);
}

static void remember(struct block_device *device, uint64_t block,
                     const void *data) {
    struct block_cache *cache = device->cache;
    if (uhashmap_get(&cache->entries, block) != NULL ||
        device->cache_limit < sizeof(struct cache_entry))
        return;
    struct cache_entry *entry = NULL;
    while (cache->bytes > device->cache_limit - sizeof(struct cache_entry)) {
        struct cache_entry *oldest = cache->oldest;
        if (oldest == NULL) {
            ufree(entry);
            return;
        }
        /* Reuse an unpinned victim without searching the allocator's heap. */
        if (entry == NULL && oldest->references == 0) {
            entry = uhashmap_remove(&cache->entries, oldest->block);
            unlink_entry(cache, entry);
            cache->bytes -= sizeof(*entry);
        } else {
            invalidate(cache, oldest->block);
        }
    }
    if (entry == NULL)
        entry = umalloc(sizeof(*entry));
    if (entry == NULL)
        return;
    *entry = (struct cache_entry){.block = block, .resident = true};
    memcpy(entry->bytes, data, sizeof(entry->bytes));
    if (!uhashmap_put(&cache->entries, block, entry)) {
        ufree(entry);
        return;
    }
    cache->bytes += sizeof(*entry);
    make_newest(cache, entry);
}

static void read_completed(void *context, int result, void *data,
                           uint32_t length) {
    struct cached_read *read = context;
    struct block_device *device = read->device;
    if (!device->failed && result == AETHER_OK && data != NULL &&
        length == BLOCK_CACHE_BLOCK_SIZE &&
        read->generation == device->cache->generation)
        remember(device, read->block, data);
    block_device_complete complete = read->complete;
    void *caller = read->context;
    ufree(read);
    complete(caller, result, data, length);
}

int block_cache_submit(struct block_device *device,
                       enum block_device_operation operation, uint64_t sector,
                       const void *data, uint32_t length, void *context,
                       block_device_complete complete) {
    struct block_cache *cache = device->cache;
    if (operation == BLOCK_DEVICE_WRITE && cache != NULL && length != 0) {
        ++cache->generation;
        uint64_t first = sector / (BLOCK_CACHE_BLOCK_SIZE / 512U);
        uint64_t last =
            (sector + length / 512U - 1) / (BLOCK_CACHE_BLOCK_SIZE / 512U);
        for (uint64_t block = first; block <= last; ++block)
            invalidate(cache, block);
    }
    if (operation != BLOCK_DEVICE_READ || length != BLOCK_CACHE_BLOCK_SIZE ||
        sector % (BLOCK_CACHE_BLOCK_SIZE / 512U) != 0 ||
        device->cache_limit == 0)
        return device->ops->submit(device->state, operation, sector, data,
                                   length, context, complete);
    if (cache == NULL) {
        cache = ucalloc(1, sizeof(*cache));
        device->cache = cache;
    }
    struct cached_read *read = cache != NULL ? umalloc(sizeof(*read)) : NULL;
    if (read == NULL)
        return device->ops->submit(device->state, operation, sector, data,
                                   length, context, complete);
    uint64_t block = sector / (BLOCK_CACHE_BLOCK_SIZE / 512U);
    struct cache_entry *entry = uhashmap_get(&cache->entries, block);
    *read = (struct cached_read){.device = device,
                                 .entry = entry,
                                 .block = block,
                                 .generation = cache->generation,
                                 .context = context,
                                 .complete = complete};
    if (entry != NULL) {
        ++entry->references;
        unlink_entry(cache, entry);
        make_newest(cache, entry);
        if (cache->tail != NULL)
            cache->tail->next = read;
        else
            cache->head = read;
        cache->tail = read;
        return AETHER_OK;
    }
    int result = device->ops->submit(device->state, operation, sector, data,
                                     length, read, read_completed);
    if (result != AETHER_OK)
        ufree(read);
    return result;
}

void block_cache_poll(struct block_device *device) {
    struct block_cache *cache = device->cache;
    if (cache == NULL)
        return;
    struct cached_read *read = cache->head;
    cache->head = cache->tail = NULL;
    /* Work enqueued by a callback runs on the next poll, bounding recursion
     * and allowing other filesystem sessions and devices to make progress. */
    while (read != NULL) {
        struct cached_read *next = read->next;
        struct cache_entry *entry = read->entry;
        read->complete(read->context,
                       device->failed ? AETHER_CLOSED : AETHER_OK,
                       device->failed ? NULL : entry->bytes,
                       device->failed ? 0 : BLOCK_CACHE_BLOCK_SIZE);
        if (--entry->references == 0 && !entry->resident)
            free_entry(cache, entry);
        ufree(read);
        read = next;
    }
}

bool block_cache_busy(const struct block_device *device) {
    return device->cache != NULL && device->cache->head != NULL;
}

void block_cache_destroy(struct block_device *device) {
    struct block_cache *cache = device->cache;
    if (cache == NULL)
        return;
    block_cache_poll(device);
    while (cache->oldest != NULL)
        invalidate(cache, cache->oldest->block);
    uhashmap_destroy(&cache->entries);
    ufree(cache);
    device->cache = NULL;
}
