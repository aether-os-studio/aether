#include "async.h"
#include "thread.h"

#include <aether/lock.h>
#include <aether/umalloc.h>

struct work_item {
    struct work_item *next;
    void *data;
    void (*function)(void *);
    bool *barrier;
};

struct os_work_queue {
    struct ulock lock;
    atomic_uint changed;
    struct nvidia_thread thread;
    nvidia_stack_t *stack;
    struct work_item *head, *tail;
    size_t unload_flushes;
    bool stopping;
};

static struct os_work_queue *global_queue;

static void enqueue(struct os_work_queue *queue, struct work_item *item) {
    if (queue->tail != NULL)
        queue->tail->next = item;
    else
        queue->head = item;
    queue->tail = item;
    nvidia_wake(&queue->changed);
}

static void work_main(void *argument) {
    struct os_work_queue *queue = argument;
    ulock_lock(&queue->lock);
    for (;;) {
        struct work_item *item = queue->head;
        if (item == NULL) {
            if (queue->stopping)
                break;
            unsigned int sequence = atomic_load(&queue->changed);
            ulock_unlock(&queue->lock);
            nvidia_wait(&queue->changed, sequence, UINT64_MAX);
            ulock_lock(&queue->lock);
            continue;
        }
        queue->head = item->next;
        if (queue->head == NULL)
            queue->tail = NULL;
        if (item->barrier != NULL) {
            *item->barrier = true;
            nvidia_wake(&queue->changed);
        } else {
            void *data = item->data;
            void (*function)(void *) = item->function;
            ufree(item);
            ulock_unlock(&queue->lock);
            if (function != NULL)
                function(data);
            else
                rm_execute_work_item(queue->stack, data);
            ulock_lock(&queue->lock);
        }
    }
    ulock_unlock(&queue->lock);
}

NV_STATUS nvidia_work_queue_create(struct os_work_queue **out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = NULL;
    struct os_work_queue *queue = ucalloc(1, sizeof(*queue));
    if (queue == NULL)
        return NV_ERR_NO_MEMORY;
    ulock_init(&queue->lock);
    atomic_init(&queue->changed, 0);
    NV_STATUS result = nvidia_stack_create(&queue->stack);
    if (result == NV_OK)
        result = nvidia_thread_start(&queue->thread, work_main, queue);
    if (result != NV_OK) {
        ufree(queue->stack);
        ufree(queue);
        return result;
    }
    *out = queue;
    return NV_OK;
}

void nvidia_work_queue_destroy(struct os_work_queue *queue) {
    if (queue == NULL)
        return;
    ulock_lock(&queue->lock);
    queue->stopping = true;
    nvidia_wake(&queue->changed);
    ulock_unlock(&queue->lock);
    nvidia_thread_join(&queue->thread);
    ufree(queue->stack);
    ufree(queue);
}

NV_STATUS nvidia_work_init(void) {
    if (global_queue != NULL)
        return NV_ERR_INVALID_STATE;
    return nvidia_work_queue_create(&global_queue);
}

void nvidia_work_shutdown(void) {
    nvidia_work_queue_destroy(global_queue);
    global_queue = NULL;
}

NV_STATUS nvidia_work_submit(struct os_work_queue *queue,
                             void (*function)(void *), void *data) {
    if (queue == NULL)
        queue = global_queue;
    if (queue == NULL)
        return NV_ERR_NOT_READY;
    struct work_item *item = ucalloc(1, sizeof(*item));
    if (item == NULL)
        return NV_ERR_NO_MEMORY;
    item->data = data;
    item->function = function;
    ulock_lock(&queue->lock);
    if (queue->stopping) {
        ulock_unlock(&queue->lock);
        ufree(item);
        return NV_ERR_NOT_READY;
    }
    enqueue(queue, item);
    ulock_unlock(&queue->lock);
    return NV_OK;
}

NV_STATUS NV_API_CALL os_queue_work_item(struct os_work_queue *queue,
                                         void *data) {
    return nvidia_work_submit(queue, NULL, data);
}

NV_STATUS NV_API_CALL os_flush_work_queue(struct os_work_queue *queue,
                                          NvBool is_unload) {
    if (queue == NULL)
        queue = global_queue;
    if (queue == NULL)
        return NV_OK;
    if (nvidia_thread_current(&queue->thread))
        return NV_ERR_ILLEGAL_ACTION;
    ulock_lock(&queue->lock);
    if (queue->stopping || (is_unload && queue->unload_flushes == SIZE_MAX)) {
        ulock_unlock(&queue->lock);
        return NV_ERR_INVALID_STATE;
    }
    queue->unload_flushes += !!is_unload;
    /* Two barriers include work requeued by callbacks preceding the first. */
    for (unsigned int pass = 0; pass < 2; ++pass) {
        bool done = false;
        struct work_item item = {.barrier = &done};
        enqueue(queue, &item);
        while (!done) {
            unsigned int sequence = atomic_load(&queue->changed);
            ulock_unlock(&queue->lock);
            nvidia_wait(&queue->changed, sequence, UINT64_MAX);
            ulock_lock(&queue->lock);
        }
    }
    queue->unload_flushes -= !!is_unload;
    ulock_unlock(&queue->lock);
    return NV_OK;
}

NvBool NV_API_CALL os_is_queue_flush_ongoing(struct os_work_queue *queue) {
    if (queue == NULL)
        queue = global_queue;
    if (queue == NULL)
        return NV_FALSE;
    ulock_lock(&queue->lock);
    bool flushing = queue->unload_flushes != 0;
    ulock_unlock(&queue->lock);
    return flushing;
}
