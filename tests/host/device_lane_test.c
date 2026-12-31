#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include "../../sys/libdevice/lane.c"

/* Both address spaces have the same shared backing. Cursors stay private. */
static void *backing;
static size_t bytes;
static unsigned mappings, wakeups;
void *umalloc(size_t size) { return malloc(size); }
void ufree(void *pointer) { free(pointer); }
int64_t aether_memory_create_shared(size_t size, uint32_t protections) {
    assert(size == bytes);
    assert(protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    return 1;
}
int64_t aether_map(const struct aether_map_options *options) {
    assert(options->flags == AETHER_MAP_SHARED && options->memory == 1);
    assert(options->length == bytes);
    ++mappings;
    return (int64_t)(uintptr_t)backing;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t length) {
    assert(!space && address == (uintptr_t)backing && length == bytes &&
           mappings);
    --mappings;
    return AETHER_OK;
}
int64_t aether_futex_wake(const uint32_t *word, uint32_t count) {
    assert(count == 1 && *word == 0);
    ++wakeups;
    return 1;
}
int64_t aether_futex_guard(uint32_t *word) { return (int64_t)(uintptr_t)word; }
int aether_destroy_handle(aether_handle_t handle) {
    atomic_store((_Atomic uint32_t *)(uintptr_t)handle, 1);
    return AETHER_OK;
}
int aether_futex_wait_many(const struct aether_futex_wait *words, size_t count,
                           uint64_t deadline) {
    assert(count == DEVICE_WAIT_WORDS);
    for (size_t i = 0; i < count; ++i)
        if (atomic_load((_Atomic uint32_t *)(uintptr_t)words[i].address) !=
            words[i].expected)
            return AETHER_BUSY;
    assert(deadline == 42);
    return AETHER_TIMED_OUT;
}

static void *stream(void *argument) {
    struct device_lane *lane = argument;
    size_t total = AETHER_PAGE_SIZE * 512 + 193;
    for (size_t offset = 0; offset < total;) {
        void *data;
        size_t length;
        int status = device_span(lane, &data, &length);
        if (status == AETHER_BUSY) {
            sched_yield();
            continue;
        }
        assert(!status && length && length <= lane->capacity);
        size_t step = lane->producer ? 137 : 83;
        if (length > step)
            length = step;
        if (length > total - offset)
            length = total - offset;
        for (size_t i = 0; i < length; ++i) {
            unsigned char *byte = (unsigned char *)data + i;
            unsigned char expected = (unsigned char)((offset + i) % 251);
            if (lane->producer)
                *byte = expected;
            else
                assert(*byte == expected);
        }
        assert(!device_advance(lane, length));
        offset += length;
    }
    return NULL;
}

static void fifo(void) {
    size_t capacity;
    assert(device_lane_size(DEVICE_TO_DRIVER, 0, &capacity, &bytes) ==
           AETHER_INVALID);
    assert(device_lane_size(DEVICE_TO_DRIVER, UINT32_MAX, &capacity, &bytes) ==
           AETHER_LIMIT);
    assert(!device_lane_size(DEVICE_TO_DRIVER, AETHER_PAGE_SIZE + 1, &capacity,
                             &bytes));
    assert(capacity == 2 * AETHER_PAGE_SIZE &&
           bytes == capacity + AETHER_PAGE_SIZE);
    backing = aligned_alloc(AETHER_PAGE_SIZE, bytes);
    assert(backing);
    memset(backing, 0, bytes);
    struct device_lane *tx = NULL, *rx = NULL;
    struct device_cap cap;
    assert(!device_lane_create(&rx, 8, DEVICE_TO_DRIVER, AETHER_PAGE_SIZE + 1,
                               &cap));
    assert(cap.length == bytes && cap.handle == 1);
    assert(cap.rights ==
           (AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP));
    assert(
        !device_lane_map(&tx, 8, DEVICE_TO_DRIVER, true, capacity, cap.handle));
    assert(!device_window(rx, 0, 1));
    struct shared *area = backing;
    uint32_t start = UINT32_MAX - 15;
    tx->position = rx->position = start;
    area->produced.position = area->consumed.position = start;
    void *data;
    size_t length;
    struct aether_futex_wait word[DEVICE_WAIT_WORDS];
    assert(!device_available(tx, &length) && length == capacity);
    assert(!device_available(rx, &length) && length == 0);
    assert(device_span(rx, &data, &length) == AETHER_BUSY);
    assert(device_wait(rx, 42) == AETHER_TIMED_OUT);
    assert(!area->produced.waiting);
    assert(!device_arm(rx, word) && word[0].expected == start);
    assert(!device_span(tx, &data, &length) && length == 16);
    assert(device_advance(tx, 17) == AETHER_INVALID);
    assert(!device_advance(tx, length) && !tx->position && wakeups == 1);
    assert(device_advance(tx, length) == AETHER_INVALID);
    device_disarm(rx);
    assert(!device_wait(rx, 42));
    assert(!device_span(rx, &data, &length) && length == 16);
    assert(!device_advance(rx, length) && !rx->position);
    /* Neither malicious cursor values nor rewriting the local shared copy
     * can produce a pointer beyond the allocated span. */
    area->produced.position = (uint32_t)capacity + 1;
    assert(device_span(rx, &data, &length) == AETHER_INVALID);
    area->produced.position = 0;
    area->consumed.position = 1;
    assert(device_span(tx, &data, &length) == AETHER_INVALID);
    area->consumed.position = 0;
    assert(!device_span(tx, &data, &length) && length == capacity);
    assert(!device_advance(tx, capacity));
    assert(device_span(tx, &data, &length) == AETHER_BUSY);
    assert(!device_arm(tx, word) && word[0].expected == 0);
    device_disarm(tx);
    assert(!device_span(rx, &data, &length) && length == capacity);
    assert(!device_advance(rx, length));
    pthread_t producer;
    assert(!pthread_create(&producer, NULL, stream, tx));
    stream(rx);
    assert(!pthread_join(producer, NULL) && rx->position == tx->position);
    assert(!device_span(tx, &data, &length));
    assert(!device_advance(tx, 1));
    device_lanes_close(&tx);
    assert(!device_span(rx, &data, &length) && length == 1);
    assert(!device_advance(rx, 1));
    assert(device_span(rx, &data, &length) == AETHER_CLOSED);
    assert(device_wait(rx, AETHER_WAIT_FOREVER) == AETHER_CLOSED);
    device_lanes_close(&rx);
    assert(!mappings);
    free(backing);
}

static void window(void) {
    size_t capacity;
    assert(device_lane_size(DEVICE_WINDOW, SIZE_MAX, &capacity, &bytes) ==
           AETHER_LIMIT);
    assert(!device_lane_size(DEVICE_WINDOW, 2 * AETHER_PAGE_SIZE + 1, &capacity,
                             &bytes));
    assert(capacity == 3 * AETHER_PAGE_SIZE && capacity == bytes);
    backing = aligned_alloc(AETHER_PAGE_SIZE, bytes);
    assert(backing);
    struct device_lane *lane = NULL;
    assert(!device_lane_map(&lane, 42, DEVICE_WINDOW, false, capacity, 1));
    assert(device_window(lane, 0, capacity) == backing);
    assert(device_window(lane, capacity - 1, 1) == (char *)backing + bytes - 1);
    assert(!device_window(lane, SIZE_MAX, 1));
    assert(!device_window(lane, 1, SIZE_MAX));
    assert(!device_window(lane, capacity, 1));
    assert(device_wait(lane, 42) == AETHER_INVALID);
    assert(device_advance(lane, 1) == AETHER_INVALID);
    device_lane_remove(&lane, 42);
    assert(!lane && !mappings);
    free(backing);
}

int main(void) {
    fifo();
    window();
}
