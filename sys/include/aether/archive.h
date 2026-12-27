#ifndef AETHER_ARCHIVE_H
#define AETHER_ARCHIVE_H

#include <aether/types.h>
#include <stddef.h>

struct aether_archive {
    const uint8_t *data;
    size_t size;
};

struct aether_archive_entry {
    const char *name;
    const uint8_t *data;
    size_t size;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t links;
    uint32_t modified;
    uint64_t identifier;
    uint64_t device;
};

int aether_archive_open(struct aether_archive *archive, const void *data,
                        size_t size);
int aether_archive_next(const struct aether_archive *archive, size_t *cursor,
                        struct aether_archive_entry *entry);
int aether_archive_find(const struct aether_archive *archive, const char *name,
                        struct aether_archive_entry *entry);

#endif
