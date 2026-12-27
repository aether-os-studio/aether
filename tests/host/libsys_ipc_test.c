#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../sys/libsys/ipc.c"

enum { PRODUCERS = 4, MESSAGES = 10000 };
static struct fast_view views[PRODUCERS];
static atomic_uint notifications;
static bool reentrant_notify;
static unsigned int publications, attempts;
static int64_t tick;
int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    return ++tick;
}

int64_t aether_call6(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                     uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    (void)a4;
    (void)a5;
    if (number == AETHER_SYS_CHANNEL_SEND) {
        if (++attempts < 3)
            return AETHER_BUSY;
        ++publications;
        return AETHER_OK;
    }
    if (number == AETHER_SYS_WAIT_QUEUE)
        return AETHER_OK;
    assert(number == AETHER_SYS_CHANNEL_NOTIFY);
    if (reentrant_notify) {
        reentrant_notify = false;
        struct aether_message message = {.cookie = 0xdef};
        assert(fast_publish(&views[1], &message, false) == AETHER_OK);
    }
    atomic_fetch_add(&notifications, 1);
    return AETHER_OK;
}

void aether_cpu_relax(void) { sched_yield(); }
uint32_t aether_online_cpus(void) { return 4; }
int aether_yield(void) { return sched_yield(); }

static void *produce(void *argument) {
    struct fast_view *view = argument;
    uint64_t id = (uint64_t)(view - views);
    for (uint64_t index = 0; index < MESSAGES; ++index) {
        struct aether_message message = {.cookie = id * MESSAGES + index,
                                         .control_length =
                                             AETHER_IPC_CONTROL_SIZE};
        memset(message.control, (int)(message.cookie % 251),
               sizeof(message.control));
        int result;
        while ((result = fast_publish(view, &message, true)) == AETHER_BUSY)
            sched_yield();
        assert(result == AETHER_OK);
    }
    return NULL;
}

int main(void) {
    for (size_t index = 0; index < FAST_VIEWS; ++index) {
        struct fast_view *view = fast_claim();
        assert(view != NULL);
        view->header = NULL;
        atomic_store(&view->channel, index + 1);
    }
    /* A full cache must fall back without creating an unretained mapping. */
    for (size_t attempt = 0; attempt < 1000; ++attempt)
        assert(fast_producer(FAST_VIEWS + 1) == NULL);
    assert(atomic_load(&notifications) == 0);
    aether_channel_fork_child();
    void *mapping = calloc(4, AETHER_PAGE_SIZE);
    assert(mapping != NULL);
    for (size_t index = 0; index < PRODUCERS; ++index)
        fast_store(&views[index], 1, mapping);
    struct aether_queue_header *header = mapping;
    struct aether_queue_control *control = views[0].control;
    struct aether_queue_consumer *consumer = views[0].consumer;
    header->fast_state = 1;
    header->fast_capacity = AETHER_QUEUE_FAST_CAPACITY;
    header->fast_watched = 1;
    header->fast_offset = AETHER_CHANNEL_ENTRIES_OFFSET;
    struct aether_message message = {0};
    atomic_store(&control->fast_publishing, 1);
    for (size_t index = 0; index < PRODUCERS; ++index)
        assert(fast_publish(&views[index], &message, true) == AETHER_BUSY);
    assert(atomic_load(&control->fast_tail) == 0);
    atomic_store(&control->fast_publishing, 0);
    header->fast_state = 0;
    assert(fast_publish(&views[0], &message, true) == AETHER_NOT_SUPPORTED);
    assert(atomic_load(&control->fast_publishing) == 0);
    header->fast_state = 1;
    header->fast_closed = 1;
    assert(fast_publish(&views[1], &message, true) == AETHER_CLOSED);
    assert(atomic_load(&control->fast_publishing) == 0);
    header->fast_closed = 0;
    for (unsigned int index = 0; index < AETHER_QUEUE_FAST_CAPACITY; ++index)
        assert(fast_publish(&views[0], &message, false) == AETHER_OK);
    assert(fast_publish(&views[1], &message, true) == AETHER_BUSY);
    assert(atomic_load(&control->fast_publishing) == 0);
    atomic_store(&consumer->fast_head, AETHER_QUEUE_FAST_CAPACITY);
    reentrant_notify = true;
    message.cookie = 0xabc;
    assert(fast_publish(&views[0], &message, true) == AETHER_OK);
    struct aether_completion completion;
    assert(receive_fast(header, control, consumer, &completion) == AETHER_OK &&
           completion.cookie == 0xabc);
    assert(receive_fast(header, control, consumer, &completion) == AETHER_OK &&
           completion.cookie == 0xdef);
    assert(atomic_exchange(&notifications, 0) == 1);
    pthread_t threads[PRODUCERS];
    for (size_t index = 0; index < PRODUCERS; ++index)
        assert(pthread_create(&threads[index], NULL, produce, &views[index]) ==
               0);
    uint64_t expected[PRODUCERS] = {0};
    for (unsigned int index = 0; index < PRODUCERS * MESSAGES; ++index) {
        struct aether_completion completion;
        int result;
        while ((result = receive_fast(header, control, consumer,
                                      &completion)) == AETHER_BUSY)
            sched_yield();
        assert(result == AETHER_OK);
        uint64_t id = completion.cookie / MESSAGES;
        assert(id < PRODUCERS &&
               completion.cookie % MESSAGES == expected[id]++);
        assert(completion.control_length == AETHER_IPC_CONTROL_SIZE);
        for (size_t byte = 0; byte < sizeof(completion.control); ++byte)
            assert(completion.control[byte] == completion.cookie % 251);
    }
    for (size_t index = 0; index < PRODUCERS; ++index) {
        assert(pthread_join(threads[index], NULL) == 0);
        assert(expected[index] == MESSAGES);
    }
    assert(atomic_load(&control->fast_tail) ==
           atomic_load(&consumer->fast_head));
    assert(atomic_load(&control->generation) ==
           PRODUCERS * MESSAGES + AETHER_QUEUE_FAST_CAPACITY + 2);
    assert(atomic_load(&notifications) == PRODUCERS * MESSAGES);
    struct aether_message request = {.capability = 1};
    assert(aether_channel_call(1, &request, 2, header, 2) == AETHER_TIMED_OUT);
    assert(attempts == 2 && !publications);
    attempts = 0;
    assert(aether_channel_call(1, &request, 2, header, 10) == AETHER_OK);
    assert(attempts == 3 && publications == 1);
    free(mapping);
    puts("LIBSYS IPC TEST PASS");
    return 0;
}
