#include "internal.h"
#include <aether/umalloc.h>

/* Each side writes one cursor. Keep the local cursor and mapping bounds in
 * private storage. Even a peer rewriting both shared words cannot direct a
 * driver outside its mapping. Power-of-two capacity makes wrap at 2^32 exact.
 */
struct cursor {
    _Alignas(64) _Atomic uint32_t position;
    _Atomic uint32_t waiting, closed;
};
struct shared {
    struct cursor produced, consumed;
};

int device_lane_size(enum device_direction direction, size_t minimum,
                     size_t *capacity, size_t *mapped) {
    if (!minimum)
        return AETHER_INVALID;
    if (direction == DEVICE_WINDOW) {
        size_t mask = AETHER_PAGE_SIZE - 1;
        if (minimum > SIZE_MAX - mask)
            return AETHER_LIMIT;
        *mapped = *capacity = (minimum + mask) & ~mask;
        return AETHER_OK;
    }
    if (direction != DEVICE_TO_DRIVER && direction != DEVICE_FROM_DRIVER)
        return AETHER_INVALID;
    size_t n = AETHER_PAGE_SIZE;
    while (n < minimum) {
        if (n > UINT32_MAX / 2)
            return AETHER_LIMIT;
        n *= 2;
    }
    if (n > SIZE_MAX - AETHER_PAGE_SIZE)
        return AETHER_LIMIT;
    *capacity = n;
    *mapped = n + AETHER_PAGE_SIZE;
    return AETHER_OK;
}

struct device_lane *device_lane_find(struct device_lane *lanes, uint32_t key) {
    while (lanes && lanes->key != key)
        lanes = lanes->next;
    return lanes;
}

static struct cursor *cursor(struct device_lane *lane, bool local) {
    struct shared *area = lane->mapping;
    return local == lane->producer ? &area->produced : &area->consumed;
}

int device_lane_create(struct device_lane **lanes, uint32_t key,
                       enum device_direction direction, size_t minimum,
                       struct device_cap *result) {
    size_t capacity, mapped;
    int status = device_lane_size(direction, minimum, &capacity, &mapped);
    if (status)
        return status;
    int64_t memory = aether_memory_create_shared(mapped, AETHER_PROT_READ |
                                                             AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    *result = (struct device_cap){
        .handle = (aether_handle_t)memory,
        .length = mapped,
        .rights = AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP};
    status =
        device_lane_map(lanes, key, direction, false, capacity, result->handle);
    if (status) {
        device_drop(result->handle);
        *result = (struct device_cap){0};
    }
    return status;
}

int device_lane_map(struct device_lane **lanes, uint32_t key,
                    enum device_direction direction, bool client,
                    size_t capacity, aether_handle_t handle) {
    size_t n, mapped;
    if (device_lane_size(direction, capacity, &n, &mapped) || capacity != n)
        return AETHER_INVALID;
    struct device_lane *lane = umalloc(sizeof(*lane));
    if (!lane)
        return AETHER_NO_MEMORY;
    int64_t address = aether_map(&(struct aether_map_options){
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_SHARED,
        .memory = handle,
        .length = mapped,
        .protections = AETHER_PROT_READ | AETHER_PROT_WRITE});
    if (address < 0) {
        ufree(lane);
        return (int)address;
    }
    *lane = (struct device_lane){.next = *lanes,
                                 .key = key,
                                 .mapped = mapped,
                                 .mapping = (void *)(uintptr_t)address,
                                 .capacity = n,
                                 .producer =
                                     client == (direction == DEVICE_TO_DRIVER),
                                 .window = direction == DEVICE_WINDOW};
    if (!lane->window) {
        int64_t guard =
            aether_futex_guard((uint32_t *)&cursor(lane, true)->closed);
        if (guard < 0) {
            (void)aether_unmap(0, (uintptr_t)lane->mapping, lane->mapped);
            ufree(lane);
            return (int)guard;
        }
        lane->guard = (aether_handle_t)guard;
    }
    *lanes = lane;
    return AETHER_OK;
}

void device_lane_remove(struct device_lane **lanes, uint32_t key) {
    while (*lanes && (*lanes)->key != key)
        lanes = &(*lanes)->next;
    struct device_lane *lane = *lanes;
    if (lane) {
        *lanes = lane->next;
        device_drop(lane->guard);
        (void)aether_unmap(0, (uintptr_t)lane->mapping, lane->mapped);
        ufree(lane);
    }
}

void device_lanes_close(struct device_lane **lanes) {
    while (*lanes)
        device_lane_remove(lanes, (*lanes)->key);
}

void *device_window(struct device_lane *lane, size_t offset, size_t length) {
    if (!lane || !lane->window || offset > lane->capacity ||
        length > lane->capacity - offset)
        return NULL;
    return (uint8_t *)lane->mapping + offset;
}

int device_available(struct device_lane *lane, size_t *length) {
    if (!lane || lane->window || !length)
        return AETHER_INVALID;
    bool closed = atomic_load_explicit(&cursor(lane, false)->closed,
                                       memory_order_acquire);
    uint32_t other = atomic_load_explicit(&cursor(lane, false)->position,
                                          memory_order_acquire);
    uint32_t capacity = (uint32_t)lane->capacity;
    uint32_t count = lane->producer ? capacity - (lane->position - other)
                                    : other - lane->position;
    if (count > capacity)
        return AETHER_INVALID;
    if (closed && (lane->producer || !count))
        return AETHER_CLOSED;
    *length = count;
    return AETHER_OK;
}

int device_span(struct device_lane *lane, void **data, size_t *length) {
    size_t available;
    if (!lane || !data || !length)
        return AETHER_INVALID;
    lane->offered = 0;
    int status = device_available(lane, &available);
    if (status)
        return status;
    if (!available)
        return AETHER_BUSY;
    uint32_t count = (uint32_t)available;
    uint32_t capacity = (uint32_t)lane->capacity;
    uint32_t at = lane->position & (capacity - 1);
    uint32_t tail = capacity - at;
    lane->offered = count < tail ? count : tail;
    *data = (uint8_t *)lane->mapping + AETHER_PAGE_SIZE + at;
    *length = lane->offered;
    return AETHER_OK;
}

int device_advance(struct device_lane *lane, size_t length) {
    if (!lane || lane->window || !length || length > lane->offered)
        return AETHER_INVALID;
    lane->offered = 0;
    lane->position += (uint32_t)length;
    struct cursor *own = cursor(lane, true);
    atomic_store_explicit(&own->position, lane->position, memory_order_seq_cst);
    if (atomic_load_explicit(&own->waiting, memory_order_seq_cst))
        (void)aether_futex_wake((const uint32_t *)&own->position, 1);
    return AETHER_OK;
}

int device_arm(struct device_lane *lane, struct aether_futex_wait *word) {
    if (!lane || lane->window || !word)
        return AETHER_INVALID;
    struct cursor *other = cursor(lane, false);
    uint32_t expected = lane->producer
                            ? lane->position - (uint32_t)lane->capacity
                            : lane->position;
    *word = (struct aether_futex_wait){.address = (uintptr_t)&other->position,
                                       .expected = expected};
    word[1] = (struct aether_futex_wait){.address = (uintptr_t)&other->closed};
    atomic_store_explicit(&other->waiting, 1, memory_order_seq_cst);
    return AETHER_OK;
}

void device_disarm(struct device_lane *lane) {
    if (!lane || lane->window)
        return;
    atomic_store_explicit(&cursor(lane, false)->waiting, 0,
                          memory_order_relaxed);
}

int device_wait(struct device_lane *lane, uint64_t deadline) {
    struct aether_futex_wait words[DEVICE_WAIT_WORDS];
    int status = device_arm(lane, words);
    if (status)
        return status;
    struct cursor *other = cursor(lane, false);
    if (atomic_load_explicit(&other->position, memory_order_seq_cst) ==
        words[0].expected)
        status = aether_futex_wait_many(words, DEVICE_WAIT_WORDS, deadline);
    device_disarm(lane);
    if (status && status != AETHER_BUSY)
        return status;
    if (atomic_load_explicit(&other->closed, memory_order_acquire) &&
        (lane->producer ||
         atomic_load_explicit(&other->position, memory_order_acquire) ==
             lane->position))
        return AETHER_CLOSED;
    return AETHER_OK;
}
