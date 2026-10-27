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

/* The bytes of files, a page at a time, kept so that reading a file nothing
 * has changed is a copy rather than a call to the service. A page shorter than
 * a page is the last one: a read that came back short found the end there, and
 * a cache that is told of every change to the file keeps that true. The caller
 * serialises every call here. */
struct fs_data_cache {
    struct fs_data_page *pages;
    uint32_t *slots;
    aether_handle_t memory;
    uint32_t hand;
};

/* Copy what is kept of [offset, offset + length) into `destination`, and say
 * whether all of it was: a read only partly kept is the service's to answer. */
bool fs_data_read(struct fs_data_cache *cache, uint64_t inode, uint64_t offset,
                  size_t length, aether_handle_t destination,
                  uint64_t destination_offset, size_t *actual);
/* Keep the pages a read of `requested` bytes at `offset` brought back, which
 * lie `received` bytes long in `source` from `source_offset`. */
void fs_data_fill(struct fs_data_cache *cache, uint64_t inode, uint64_t offset,
                  size_t requested, size_t received, aether_handle_t source,
                  uint64_t source_offset);
void fs_data_forget(struct fs_data_cache *cache, uint64_t inode);
void fs_data_clear(struct fs_data_cache *cache);

#endif
