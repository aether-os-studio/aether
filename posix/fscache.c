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
