#include <aether/hashmap.h>
#include <aether/umalloc.h>

static size_t bucket(uint64_t key, size_t mask) {
    key ^= key >> 30;
    key *= UINT64_C(0xbf58476d1ce4e5b9);
    key ^= key >> 27;
    key *= UINT64_C(0x94d049bb133111eb);
    key ^= key >> 31;
    return (size_t)key & mask;
}

static struct uhashmap_entry *find(const struct uhashmap *map, uint64_t key) {
    size_t mask = map->capacity - 1;
    size_t index = bucket(key, mask);
    while (map->entries[index].value != NULL && map->entries[index].key != key)
        index = (index + 1) & mask;
    return &map->entries[index];
}

bool uhashmap_reserve(struct uhashmap *map, size_t count) {
    if (count <= map->capacity - map->capacity / 4)
        return true;
    size_t capacity = map->capacity != 0 ? map->capacity : 16;
    while (count > capacity - capacity / 4) {
        if (capacity > SIZE_MAX / 2)
            return false;
        capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(struct uhashmap_entry))
        return false;
    struct uhashmap grown = {
        .entries = ucalloc(capacity, sizeof(struct uhashmap_entry)),
        .capacity = capacity,
        .count = map->count};
    if (grown.entries == NULL)
        return false;
    for (size_t index = 0; index < map->capacity; ++index) {
        struct uhashmap_entry entry = map->entries[index];
        if (entry.value != NULL)
            *find(&grown, entry.key) = entry;
    }
    ufree(map->entries);
    *map = grown;
    return true;
}

bool uhashmap_put(struct uhashmap *map, uint64_t key, void *value) {
    if (value == NULL)
        return false;
    if (map->capacity != 0) {
        struct uhashmap_entry *entry = find(map, key);
        if (entry->value != NULL) {
            entry->value = value;
            return true;
        }
    }
    if (map->count == SIZE_MAX || !uhashmap_reserve(map, map->count + 1))
        return false;
    *find(map, key) = (struct uhashmap_entry){.key = key, .value = value};
    ++map->count;
    return true;
}

void *uhashmap_get(const struct uhashmap *map, uint64_t key) {
    return map->capacity != 0 ? find(map, key)->value : NULL;
}

void *uhashmap_remove(struct uhashmap *map, uint64_t key) {
    if (map->capacity == 0)
        return NULL;
    struct uhashmap_entry *entry = find(map, key);
    void *value = entry->value;
    if (value == NULL)
        return NULL;
    size_t mask = map->capacity - 1;
    size_t hole = (size_t)(entry - map->entries);
    size_t index = (hole + 1) & mask;
    /* Shift probe chains back so churn never accumulates tombstones. */
    while (map->entries[index].value != NULL) {
        size_t home = bucket(map->entries[index].key, mask);
        if (((hole - home) & mask) < ((index - home) & mask)) {
            map->entries[hole] = map->entries[index];
            hole = index;
        }
        index = (index + 1) & mask;
    }
    map->entries[hole] = (struct uhashmap_entry){0};
    --map->count;
    return value;
}

void uhashmap_destroy(struct uhashmap *map) {
    ufree(map->entries);
    *map = (struct uhashmap){0};
}
