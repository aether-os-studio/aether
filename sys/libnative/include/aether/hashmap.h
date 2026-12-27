#ifndef AETHER_HASHMAP_H
#define AETHER_HASHMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct uhashmap_entry {
    uint64_t key;
    void *value;
};

/* Initialize with {0}. Values must be non-NULL; callers synchronize access. */
struct uhashmap {
    struct uhashmap_entry *entries;
    size_t capacity;
    size_t count;
};

bool uhashmap_reserve(struct uhashmap *map, size_t count);
bool uhashmap_put(struct uhashmap *map, uint64_t key, void *value);
void *uhashmap_get(const struct uhashmap *map, uint64_t key);
void *uhashmap_remove(struct uhashmap *map, uint64_t key);
void uhashmap_destroy(struct uhashmap *map);

#endif
