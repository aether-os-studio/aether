#include <aether/hashmap.h>
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

static bool fail_allocation;
void *ucalloc(size_t count, size_t size) {
    return fail_allocation ? NULL : calloc(count, size);
}
void ufree(void *pointer) { free(pointer); }

static uint64_t random_word(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

int main(void) {
    struct uhashmap map = {0};
    unsigned values[4096];
    bool present[4096] = {0};
    assert(uhashmap_get(&map, 0) == NULL);
    assert(uhashmap_remove(&map, 0) == NULL);
    assert(!uhashmap_put(&map, 0, NULL));
    for (unsigned index = 0; index < 4096; ++index) {
        values[index] = index;
        assert(uhashmap_put(&map, (uint64_t)index << 32, &values[index]));
        present[index] = true;
    }
    assert(uhashmap_put(&map, UINT64_MAX, &values[0]));
    assert(uhashmap_remove(&map, UINT64_MAX) == &values[0]);
    fail_allocation = true;
    assert(!uhashmap_reserve(&map, map.capacity));
    assert(!uhashmap_reserve(&map, SIZE_MAX));
    assert(map.count == 4096);
    fail_allocation = false;
    uint64_t state = 42;
    for (unsigned iteration = 0; iteration < 100000; ++iteration) {
        unsigned index = (unsigned)(random_word(&state) % 4096);
        uint64_t key = (uint64_t)index << 32;
        if (random_word(&state) & 1) {
            assert(uhashmap_put(&map, key, &values[index]));
            present[index] = true;
        } else {
            assert(uhashmap_remove(&map, key) ==
                   (present[index] ? &values[index] : NULL));
            present[index] = false;
        }
        if (iteration % 1000 == 0) {
            size_t count = 0;
            for (unsigned slot = 0; slot < 4096; ++slot) {
                assert(uhashmap_get(&map, (uint64_t)slot << 32) ==
                       (present[slot] ? &values[slot] : NULL));
                count += present[slot];
            }
            assert(map.count == count);
        }
    }
    for (unsigned index = 0; index < 4096; ++index)
        (void)uhashmap_remove(&map, (uint64_t)index << 32);
    assert(map.count == 0);
    assert(uhashmap_put(&map, 0, &values[0]));
    uhashmap_destroy(&map);
    assert(map.entries == NULL && map.capacity == 0 && map.count == 0);
    puts("hashmap: growth, collisions, churn and failed growth passed");
    return 0;
}
