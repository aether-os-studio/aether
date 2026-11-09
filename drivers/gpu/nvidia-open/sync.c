#include <os-interface.h>

#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <limits.h>
#include <stdatomic.h>

struct semaphore {
    atomic_uint count;
};

struct rwlock {
    struct ulock gate;
    atomic_uint readers;
};

struct os_wait_queue {
    atomic_uint done;
};

static const uint32_t *word(const atomic_uint *value) {
    return (const uint32_t *)value;
}

NV_STATUS NV_API_CALL os_alloc_mutex(void **out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    struct ulock *lock = ucalloc(1, sizeof(*lock));
    *out = lock;
    if (lock == NULL)
        return NV_ERR_NO_MEMORY;
    ulock_init(lock);
    return NV_OK;
}

void NV_API_CALL os_free_mutex(void *lock) { ufree(lock); }

NV_STATUS NV_API_CALL os_acquire_mutex(void *lock) {
    ulock_lock(lock);
    return NV_OK;
}

NV_STATUS NV_API_CALL os_cond_acquire_mutex(void *lock) {
    return ulock_try(lock) ? NV_OK : NV_ERR_TIMEOUT_RETRY;
}

void NV_API_CALL os_release_mutex(void *lock) { ulock_unlock(lock); }

NV_STATUS NV_API_CALL os_alloc_spinlock(void **out) {
    return os_alloc_mutex(out);
}

void NV_API_CALL os_free_spinlock(void *lock) { os_free_mutex(lock); }

NvU64 NV_API_CALL os_acquire_spinlock(void *lock) {
    /* Interrupts arrive on native threads, so no CPU interrupt flags change. */
    ulock_lock(lock);
    return 0;
}

void NV_API_CALL os_release_spinlock(void *lock, NvU64 flags) {
    (void)flags;
    ulock_unlock(lock);
}

void *NV_API_CALL os_alloc_semaphore(NvU32 count) {
    struct semaphore *semaphore = ucalloc(1, sizeof(*semaphore));
    if (semaphore != NULL)
        atomic_init(&semaphore->count, count);
    return semaphore;
}

void NV_API_CALL os_free_semaphore(void *semaphore) { ufree(semaphore); }

NV_STATUS NV_API_CALL os_cond_acquire_semaphore(void *pointer) {
    struct semaphore *semaphore = pointer;
    unsigned int count =
        atomic_load_explicit(&semaphore->count, memory_order_relaxed);
    while (count != 0) {
        if (atomic_compare_exchange_weak_explicit(
                &semaphore->count, &count, count - 1U, memory_order_acquire,
                memory_order_relaxed))
            return NV_OK;
    }
    return NV_ERR_TIMEOUT_RETRY;
}

NV_STATUS NV_API_CALL os_acquire_semaphore(void *pointer) {
    struct semaphore *semaphore = pointer;
    for (;;) {
        if (os_cond_acquire_semaphore(semaphore) == NV_OK)
            return NV_OK;
        int result = aether_futex_wait(word(&semaphore->count), 0, UINT64_MAX);
        if (result != AETHER_OK && result != AETHER_BUSY &&
            result != AETHER_INTERRUPTED)
            return NV_ERR_INVALID_STATE;
    }
}

NV_STATUS NV_API_CALL os_release_semaphore(void *pointer) {
    struct semaphore *semaphore = pointer;
    unsigned int count =
        atomic_load_explicit(&semaphore->count, memory_order_relaxed);
    do {
        if (count == UINT_MAX)
            return NV_ERR_INVALID_STATE;
    } while (!atomic_compare_exchange_weak_explicit(
        &semaphore->count, &count, count + 1U, memory_order_release,
        memory_order_relaxed));
    (void)aether_futex_wake(word(&semaphore->count), 1);
    return NV_OK;
}

void *NV_API_CALL os_alloc_rwlock(void) {
    struct rwlock *lock = ucalloc(1, sizeof(*lock));
    if (lock != NULL) {
        ulock_init(&lock->gate);
        atomic_init(&lock->readers, 0);
    }
    return lock;
}

void NV_API_CALL os_free_rwlock(void *lock) { ufree(lock); }

static NV_STATUS read_locked(struct rwlock *lock) {
    NV_STATUS result = NV_OK;
    if (atomic_load_explicit(&lock->readers, memory_order_relaxed) == UINT_MAX)
        result = NV_ERR_INVALID_STATE;
    else
        (void)atomic_fetch_add_explicit(&lock->readers, 1,
                                        memory_order_acquire);
    ulock_unlock(&lock->gate);
    return result;
}

NV_STATUS NV_API_CALL os_acquire_rwlock_read(void *pointer) {
    struct rwlock *lock = pointer;
    ulock_lock(&lock->gate);
    return read_locked(lock);
}

NV_STATUS NV_API_CALL os_cond_acquire_rwlock_read(void *pointer) {
    struct rwlock *lock = pointer;
    if (!ulock_try(&lock->gate))
        return NV_ERR_TIMEOUT_RETRY;
    return read_locked(lock);
}

NV_STATUS NV_API_CALL os_acquire_rwlock_write(void *pointer) {
    struct rwlock *lock = pointer;
    ulock_lock(&lock->gate);
    unsigned int readers;
    while ((readers = atomic_load_explicit(&lock->readers,
                                           memory_order_acquire)) != 0) {
        int result =
            aether_futex_wait(word(&lock->readers), readers, UINT64_MAX);
        if (result != AETHER_OK && result != AETHER_BUSY &&
            result != AETHER_INTERRUPTED) {
            ulock_unlock(&lock->gate);
            return NV_ERR_INVALID_STATE;
        }
    }
    return NV_OK;
}

NV_STATUS NV_API_CALL os_cond_acquire_rwlock_write(void *pointer) {
    struct rwlock *lock = pointer;
    if (!ulock_try(&lock->gate))
        return NV_ERR_TIMEOUT_RETRY;
    if (atomic_load_explicit(&lock->readers, memory_order_acquire) == 0)
        return NV_OK;
    ulock_unlock(&lock->gate);
    return NV_ERR_TIMEOUT_RETRY;
}

void NV_API_CALL os_release_rwlock_read(void *pointer) {
    struct rwlock *lock = pointer;
    if (atomic_fetch_sub_explicit(&lock->readers, 1, memory_order_release) == 1)
        (void)aether_futex_wake(word(&lock->readers), 1);
}

void NV_API_CALL os_release_rwlock_write(void *pointer) {
    struct rwlock *lock = pointer;
    ulock_unlock(&lock->gate);
}

NV_STATUS NV_API_CALL os_alloc_wait_queue(os_wait_queue **out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *out = ucalloc(1, sizeof(**out));
    if (*out == NULL)
        return NV_ERR_NO_MEMORY;
    atomic_init(&(*out)->done, 0);
    return NV_OK;
}

void NV_API_CALL os_free_wait_queue(os_wait_queue *queue) { ufree(queue); }

static void completion_wait(os_wait_queue *queue, bool interruptible) {
    while (atomic_load_explicit(&queue->done, memory_order_acquire) == 0) {
        int result = aether_futex_wait(word(&queue->done), 0, UINT64_MAX);
        if (interruptible && result == AETHER_INTERRUPTED)
            return;
        if (result != AETHER_OK && result != AETHER_BUSY &&
            result != AETHER_INTERRUPTED) {
            static const char message[] =
                "nvidia-open: invalid completion wait";
            aether_log_panic(message, sizeof(message) - 1U);
        }
    }
}

void NV_API_CALL os_wait_uninterruptible(os_wait_queue *queue) {
    completion_wait(queue, false);
}

void NV_API_CALL os_wait_interruptible(os_wait_queue *queue) {
    completion_wait(queue, true);
}

void NV_API_CALL os_wake_up(os_wait_queue *queue) {
    /* Linux complete_all() remains signalled for current and future waiters. */
    atomic_store_explicit(&queue->done, 1, memory_order_release);
    (void)aether_futex_wake(word(&queue->done), UINT32_MAX);
}
