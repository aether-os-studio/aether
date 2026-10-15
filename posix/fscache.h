#ifndef POSIX_FSCACHE_H
#define POSIX_FSCACHE_H

#include <aether/fs.h>
#include <aether/hashmap.h>

struct fs_metadata_cache {
    struct uhashmap names, stats;
    size_t bytes;
    size_t limit;
};

bool fs_metadata_get(struct fs_metadata_cache *cache, uint32_t operation,
                     uint64_t inode, const char *name, int *status,
                     struct aether_fs_stat *stat);
void fs_metadata_put(struct fs_metadata_cache *cache, uint32_t operation,
                     uint64_t inode, const char *name, int status,
                     const struct aether_fs_stat *stat);
void fs_metadata_invalidate(struct fs_metadata_cache *cache, uint32_t operation,
                            uint64_t inode);
void fs_metadata_clear(struct fs_metadata_cache *cache);

#endif
