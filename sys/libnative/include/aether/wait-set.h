#ifndef AETHER_WAIT_SET_H
#define AETHER_WAIT_SET_H
#include <aether/ipc.h>

/* Rebuild the set after each dispatch pass. The backing array is reused
 * across waits, and shrinks when endpoints go away. */
struct uwait_set {
    struct aether_queue_wait *entries;
    size_t count, capacity;
};

void uwait_reset(struct uwait_set *set);
void uwait_destroy(struct uwait_set *set);
int uwait_add(struct uwait_set *set, aether_handle_t queue, uint64_t sequence);
int uwait_until(const struct uwait_set *set, uint64_t deadline);
#endif
