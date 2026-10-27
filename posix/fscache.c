#include "fscache.h"
#include <aether/string.h>
#include <aether/umalloc.h>
#include <aether/syscall.h>

#define METADATA_CACHE_BYTES (8U * 1024U * 1024U)

struct cached_name {
    uint64_t parent, inode;
    int status;
    char name[AETHER_FS_NAME_MAX + 1];
};

static uint64_t name_key(uint64_t parent, const char *name) {
    uint64_t key = UINT64_C(14695981039346656037) ^ parent;
    for (size_t index = 0; name[index] != 0; ++index) {
        key ^= (uint8_t)name[index];
        key *= UINT64_C(1099511628211);
    }
    return key;
}

void fs_metadata_clear(struct fs_metadata_cache *cache) {
    for (size_t index = 0; index < cache->names.capacity; ++index)
        ufree(cache->names.entries[index].value);
    for (size_t index = 0; index < cache->stats.capacity; ++index)
        ufree(cache->stats.entries[index].value);
    uhashmap_destroy(&cache->names);
    uhashmap_destroy(&cache->stats);
    cache->bytes = 0;
}

bool fs_metadata_get(struct fs_metadata_cache *cache, uint32_t operation,
                     uint64_t inode, const char *name, int *status,
                     struct aether_fs_stat *stat) {
    if (operation == AETHER_FS_LOOKUP && name != NULL) {
        struct cached_name *entry =
            uhashmap_get(&cache->names, name_key(inode, name));
        /* Hash collisions only cost a miss, never a different file's data. */
        if (entry == NULL || entry->parent != inode ||
            strlen(entry->name) != strlen(name) ||
            memcmp(entry->name, name, strlen(name)) != 0)
            return false;
        if (entry->status != AETHER_OK) {
            *status = entry->status;
            return true;
        }
        inode = entry->inode;
    } else if (operation != AETHER_FS_STAT)
        return false;
    struct aether_fs_stat *known = uhashmap_get(&cache->stats, inode);
    if (known == NULL)
        return false;
    *stat = *known;
    *status = AETHER_OK;
    return true;
}

void fs_metadata_put(struct fs_metadata_cache *cache, uint32_t operation,
                     uint64_t inode, const char *name, int status,
                     const struct aether_fs_stat *stat) {
    if (operation != AETHER_FS_STAT && operation != AETHER_FS_LOOKUP)
        return;
    if (status != AETHER_OK &&
        !(operation == AETHER_FS_LOOKUP && status == AETHER_NOT_FOUND))
        return;
    if (cache->limit == 0) {
        struct aether_kernel_info info;
        cache->limit = METADATA_CACHE_BYTES;
        if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) ==
            sizeof(info)) {
            uint64_t budget = info.total_pages * info.page_size / 128;
            if (budget < cache->limit)
                cache->limit = budget > 4096 ? (size_t)budget : 4096;
        }
    }
    if (cache->bytes >= cache->limit)
        fs_metadata_clear(cache);
    if (status == AETHER_OK) {
        struct aether_fs_stat *known = uhashmap_get(&cache->stats, stat->inode);
        if (known != NULL)
            *known = *stat;
        else {
            known = umalloc(sizeof(*known));
            if (known != NULL) {
                *known = *stat;
                if (uhashmap_put(&cache->stats, stat->inode, known))
                    cache->bytes += sizeof(*known);
                else
                    ufree(known);
            }
        }
    }
    if (operation != AETHER_FS_LOOKUP || name == NULL ||
        strlen(name) > AETHER_FS_NAME_MAX)
        return;
    uint64_t key = name_key(inode, name);
    struct cached_name *entry = uhashmap_get(&cache->names, key);
    if (entry == NULL) {
        entry = umalloc(sizeof(*entry));
        if (entry == NULL)
            return;
        if (!uhashmap_put(&cache->names, key, entry)) {
            ufree(entry);
            return;
        }
        cache->bytes += sizeof(*entry);
    }
    *entry =
        (struct cached_name){.parent = inode,
                             .inode = status == AETHER_OK ? stat->inode : 0,
                             .status = status};
    memcpy(entry->name, name, strlen(name) + 1);
}

static void forget_stat(struct fs_metadata_cache *cache, uint64_t inode) {
    void *stat = uhashmap_remove(&cache->stats, inode);
    if (stat != NULL) {
        cache->bytes -= sizeof(struct aether_fs_stat);
        ufree(stat);
    }
}

void fs_metadata_invalidate(struct fs_metadata_cache *cache, uint32_t operation,
                            uint64_t inode) {
    switch (operation) {
    case AETHER_FS_CREATE:
    case AETHER_FS_MKDIR: {
        forget_stat(cache, inode);
        /* Creation changes this directory and its possible existing target.
         * Keep unrelated directories and library metadata resident. */
        for (size_t index = 0; index < cache->names.capacity;) {
            struct uhashmap_entry *slot = &cache->names.entries[index];
            struct cached_name *entry = slot->value;
            if (entry == NULL || entry->parent != inode) {
                ++index;
                continue;
            }
            forget_stat(cache, entry->inode);
            ufree(uhashmap_remove(&cache->names, slot->key));
            cache->bytes -= sizeof(*entry);
        }
        break;
    }
    case AETHER_FS_UNLINK:
    case AETHER_FS_RENAME:
        /* Directory entries, parent timestamps, links and reused inodes all
         * change in a namespace mutation. */
        fs_metadata_clear(cache);
        break;
    case AETHER_FS_WRITE:
    case AETHER_FS_TRUNCATE:
    case AETHER_FS_CHMOD:
    case AETHER_FS_CHOWN:
    case AETHER_FS_UTIMENS: {
        forget_stat(cache, inode);
        break;
    }
    default:
        break;
    }
}

/* Eight megabytes of pages. The table has twice as many places as there are
 * pages, so a probe ends at an empty place soon. */
#define DATA_PAGE_SIZE 4096U
#define DATA_PAGES 2048U
#define DATA_PLACES (2U * DATA_PAGES)

struct fs_data_page {
    uint64_t inode, index;
    uint32_t slot;
    /* How many bytes from the start of the page are known, zero for an empty
     * place, and whether the file ends where they do. */
    uint16_t length;
    bool end;
};

static size_t data_place(uint64_t inode, uint64_t index) {
    uint64_t key = (inode * UINT64_C(0x9e3779b97f4a7c15)) ^
                   (index * UINT64_C(0xc2b2ae3d27d4eb4f));
    return (size_t)(key >> 32) % DATA_PLACES;
}

static struct fs_data_page *data_find(struct fs_data_cache *cache,
                                      uint64_t inode, uint64_t index) {
    for (size_t probe = 0, place = data_place(inode, index);
         probe < DATA_PLACES; ++probe, place = (place + 1) % DATA_PLACES) {
        struct fs_data_page *page = &cache->pages[place];
        if (page->length == 0)
            return NULL;
        if (page->inode == inode && page->index == index)
            return page;
    }
    return NULL;
}

/* Take a page out of its place, moving up the ones after it that probed past
 * it, so that a probe never stops at a hole its own page is beyond. */
static void data_remove(struct fs_data_cache *cache,
                        struct fs_data_page *page) {
    size_t hole = (size_t)(page - cache->pages);
    cache->slots[page->slot] = UINT32_MAX;
    page->length = 0;
    for (size_t place = (hole + 1) % DATA_PLACES;
         cache->pages[place].length != 0; place = (place + 1) % DATA_PLACES) {
        struct fs_data_page *next = &cache->pages[place];
        size_t home = data_place(next->inode, next->index);
        /* Whether the hole lies on the way from this page's home to it. */
        bool passes = hole <= place ? home <= hole || home > place
                                    : home <= hole && home > place;
        if (!passes)
            continue;
        cache->pages[hole] = *next;
        cache->slots[next->slot] = (uint32_t)hole;
        next->length = 0;
        hole = place;
    }
}

static bool data_ready(struct fs_data_cache *cache) {
    if (cache->memory != 0)
        return true;
    cache->pages = ucalloc(DATA_PLACES, sizeof(*cache->pages));
    cache->slots = umalloc(DATA_PAGES * sizeof(*cache->slots));
    int64_t memory =
        cache->pages != NULL && cache->slots != NULL
            ? aether_memory_create((size_t)DATA_PAGES * DATA_PAGE_SIZE,
                                   AETHER_PROT_READ | AETHER_PROT_WRITE)
            : AETHER_NO_MEMORY;
    if (memory < 0) {
        ufree(cache->pages);
        ufree(cache->slots);
        cache->pages = NULL;
        cache->slots = NULL;
        return false;
    }
    for (size_t slot = 0; slot < DATA_PAGES; ++slot)
        cache->slots[slot] = UINT32_MAX;
    cache->memory = (aether_handle_t)memory;
    return true;
}

bool fs_data_read(struct fs_data_cache *cache, uint64_t inode, uint64_t offset,
                  size_t length, aether_handle_t destination,
                  uint64_t destination_offset, size_t *actual) {
    *actual = 0;
    if (cache->memory == 0)
        return false;
    /* Every page is looked up before anything is copied, so that a read only
     * partly kept costs no copy at all. */
    size_t copied = 0;
    for (int pass = 0; pass < 2; ++pass) {
        size_t done = 0;
        while (done < length) {
            uint64_t at = offset + done;
            const struct fs_data_page *page =
                data_find(cache, inode, at / DATA_PAGE_SIZE);
            if (page == NULL)
                return false;
            size_t within = (size_t)(at % DATA_PAGE_SIZE);
            size_t take = page->length > within ? page->length - within : 0;
            size_t wanted = DATA_PAGE_SIZE - within;
            if (wanted > length - done)
                wanted = length - done;
            /* Bytes past what is known are the service's to say, unless the
             * file is known to end before them. */
            if (take < wanted && !page->end)
                return false;
            if (take > wanted)
                take = wanted;
            if (pass == 1 && take != 0 &&
                aether_memory_copy(
                    cache->memory,
                    (uint64_t)page->slot * DATA_PAGE_SIZE + within, destination,
                    destination_offset + done, take) != AETHER_OK)
                return false;
            done += take;
            /* The last page of the file ends the read wherever it ends. */
            if (take < wanted)
                break;
        }
        copied = done;
    }
    *actual = copied;
    return true;
}

void fs_data_fill(struct fs_data_cache *cache, uint64_t inode, uint64_t offset,
                  size_t requested, size_t received, aether_handle_t source,
                  uint64_t source_offset) {
    if (offset % DATA_PAGE_SIZE != 0 || received > requested ||
        !data_ready(cache))
        return;
    for (size_t done = 0; done < received; done += DATA_PAGE_SIZE) {
        size_t length =
            received - done < DATA_PAGE_SIZE ? received - done : DATA_PAGE_SIZE;
        /* A read that came back short found the end of the file; one that was
         * given all it asked for says nothing about what lies past it. */
        bool end = length < DATA_PAGE_SIZE && received < requested;
        uint64_t index = (offset + done) / DATA_PAGE_SIZE;
        struct fs_data_page *page = data_find(cache, inode, index);
        /* What is already known of the page is not traded for less of it. */
        if (page != NULL && (page->end || page->length > length))
            continue;
        if (page == NULL) {
            uint32_t slot = cache->hand;
            cache->hand = (cache->hand + 1) % DATA_PAGES;
            if (cache->slots[slot] != UINT32_MAX)
                data_remove(cache, &cache->pages[cache->slots[slot]]);
            size_t place = data_place(inode, index);
            while (cache->pages[place].length != 0)
                place = (place + 1) % DATA_PLACES;
            page = &cache->pages[place];
            *page = (struct fs_data_page){
                .inode = inode, .index = index, .slot = slot};
            cache->slots[slot] = (uint32_t)place;
        }
        if (aether_memory_copy(source, source_offset + done, cache->memory,
                               (uint64_t)page->slot * DATA_PAGE_SIZE,
                               length) != AETHER_OK) {
            page->length = 1; /* placeholder so the removal can probe it */
            data_remove(cache, page);
            return;
        }
        page->length = (uint16_t)length;
        page->end = end;
    }
}

void fs_data_forget(struct fs_data_cache *cache, uint64_t inode) {
    if (cache->memory == 0)
        return;
    for (size_t place = 0; place < DATA_PLACES;) {
        struct fs_data_page *page = &cache->pages[place];
        /* A removal can move a later page into this place, so the place is
         * looked at again rather than stepped past. */
        if (page->length != 0 && page->inode == inode)
            data_remove(cache, page);
        else
            ++place;
    }
}

void fs_data_clear(struct fs_data_cache *cache) {
    if (cache->memory == 0)
        return;
    for (size_t place = 0; place < DATA_PLACES; ++place)
        cache->pages[place].length = 0;
    for (size_t slot = 0; slot < DATA_PAGES; ++slot)
        cache->slots[slot] = UINT32_MAX;
}
