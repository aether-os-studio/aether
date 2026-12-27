#include <aether/wait-set.h>
#include <aether/umalloc.h>

void uwait_reset(struct uwait_set *set) {
    if (set->count && set->count < set->capacity / 4) {
        size_t capacity = set->count * 2;
        struct aether_queue_wait *entries =
            urealloc(set->entries, capacity * sizeof(*entries));
        if (entries) {
            set->capacity = capacity;
            set->entries = entries;
        }
    }
    set->count = 0;
}

void uwait_destroy(struct uwait_set *set) {
    ufree(set->entries);
    *set = (struct uwait_set){0};
}

int uwait_add(struct uwait_set *set, aether_handle_t queue, uint64_t sequence) {
    if (set->count == set->capacity) {
        if (set->capacity > SIZE_MAX / 2 / sizeof(*set->entries))
            return AETHER_LIMIT;
        size_t capacity = set->capacity ? set->capacity * 2 : 4;
        struct aether_queue_wait *entries =
            urealloc(set->entries, capacity * sizeof(*entries));
        if (!entries)
            return AETHER_NO_MEMORY;
        set->entries = entries;
        set->capacity = capacity;
    }
    set->entries[set->count++] = (struct aether_queue_wait){queue, sequence};
    return AETHER_OK;
}

int uwait_until(const struct uwait_set *set, uint64_t deadline) {
    return aether_wait_queues(set->entries, set->count, deadline);
}
