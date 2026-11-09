#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <aether/cpu.h>

#include "../../drivers/gpu/nvidia-open/sync.c"
#include "../../drivers/gpu/nvidia-open/nvlink.c"

static atomic_size_t allocations;
static atomic_int wait_error;
static bool fail_allocation;

void *umalloc(size_t size) { return ucalloc(1, size); }

void *ucalloc(size_t count, size_t size) {
    if (fail_allocation)
        return NULL;
    void *data = calloc(count, size);
    assert(data != NULL);
    atomic_fetch_add(&allocations, 1);
    return data;
}

void ufree(void *data) {
    if (data != NULL) {
        assert(atomic_fetch_sub(&allocations, 1) != 0);
        free(data);
    }
}

int aether_futex_wait(const uint32_t *value, uint32_t expected,
                      uint64_t deadline) {
    assert(deadline == UINT64_MAX);
    int injected = atomic_exchange(&wait_error, 0);
    if (injected != 0)
        return injected;
    if (syscall(SYS_futex, value, FUTEX_WAIT_PRIVATE, expected, NULL, NULL,
                0) == 0)
        return AETHER_OK;
    if (errno == EAGAIN)
        return AETHER_BUSY;
    if (errno == EINTR)
        return AETHER_INTERRUPTED;
    abort();
}

int64_t aether_futex_wake(const uint32_t *value, uint32_t count) {
    int wake_count = count > INT_MAX ? INT_MAX : (int)count;
    long result = syscall(SYS_futex, value, FUTEX_WAKE_PRIVATE, wake_count,
                          NULL, NULL, 0);
    assert(result >= 0);
    return result;
}

uint32_t aether_online_cpus(void) { return 2; }
void aether_cpu_relax(void) { sched_yield(); }

NV_STATUS os_get_current_thread(NvU64 *out) {
    *out = (NvU64)syscall(SYS_gettid);
    return NV_OK;
}

NvBool os_is_administrator(void) { return NV_TRUE; }
NvS32 os_string_compare(const char *left, const char *right) {
    return strcmp(left, right);
}
NV_STATUS os_delay(NvU32 milliseconds) {
    assert(milliseconds == 3);
    return NV_OK;
}
int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    return INT64_C(1234567890123);
}
void aether_io_barrier(void) { atomic_thread_fence(memory_order_seq_cst); }

void aether_log_panic(const char *message, size_t length) {
    (void)fwrite(message, 1, length, stderr);
    abort();
}

static void allocation_failure(void) {
    fail_allocation = true;
    void *lock = (void *)1;
    os_wait_queue *queue = (void *)1;
    assert(os_alloc_mutex(NULL) == NV_ERR_INVALID_ARGUMENT);
    assert(os_alloc_mutex(&lock) == NV_ERR_NO_MEMORY && lock == NULL);
    assert(os_alloc_spinlock(&lock) == NV_ERR_NO_MEMORY && lock == NULL);
    assert(os_alloc_semaphore(0) == NULL && os_alloc_rwlock() == NULL);
    assert(os_alloc_wait_queue(NULL) == NV_ERR_INVALID_ARGUMENT);
    assert(os_alloc_wait_queue(&queue) == NV_ERR_NO_MEMORY && queue == NULL);
    assert(nvlink_allocLock() == NULL && nvlink_malloc(16) == NULL);
    fail_allocation = false;
}

static void try_locks(void) {
    void *lock;
    assert(os_alloc_mutex(&lock) == NV_OK);
    assert(os_acquire_mutex(lock) == NV_OK);
    assert(os_cond_acquire_mutex(lock) == NV_ERR_TIMEOUT_RETRY);
    os_release_mutex(lock);
    assert(os_cond_acquire_mutex(lock) == NV_OK);
    os_release_mutex(lock);
    os_free_mutex(lock);
    assert(os_alloc_spinlock(&lock) == NV_OK);
    NvU64 flags = os_acquire_spinlock(lock);
    assert(os_cond_acquire_mutex(lock) == NV_ERR_TIMEOUT_RETRY);
    os_release_spinlock(lock, flags);
    os_free_spinlock(lock);

    lock = os_alloc_rwlock();
    assert(lock != NULL);
    assert(os_cond_acquire_rwlock_read(lock) == NV_OK);
    assert(os_cond_acquire_rwlock_read(lock) == NV_OK);
    assert(os_cond_acquire_rwlock_write(lock) == NV_ERR_TIMEOUT_RETRY);
    os_release_rwlock_read(lock);
    os_release_rwlock_read(lock);
    assert(os_cond_acquire_rwlock_write(lock) == NV_OK);
    assert(os_cond_acquire_rwlock_read(lock) == NV_ERR_TIMEOUT_RETRY);
    assert(os_cond_acquire_rwlock_write(lock) == NV_ERR_TIMEOUT_RETRY);
    os_release_rwlock_write(lock);
    os_free_rwlock(lock);

    void *semaphore = os_alloc_semaphore(UINT32_MAX);
    assert(semaphore != NULL);
    assert(os_release_semaphore(semaphore) == NV_ERR_INVALID_STATE);
    assert(os_cond_acquire_semaphore(semaphore) == NV_OK);
    assert(os_release_semaphore(semaphore) == NV_OK);
    os_free_semaphore(semaphore);
}

static void failed_waits(void) {
    void *semaphore = os_alloc_semaphore(0);
    assert(semaphore != NULL);
    atomic_store(&wait_error, AETHER_INVALID);
    assert(os_acquire_semaphore(semaphore) == NV_ERR_INVALID_STATE);
    os_free_semaphore(semaphore);
    void *lock = os_alloc_rwlock();
    assert(lock != NULL && os_acquire_rwlock_read(lock) == NV_OK);
    atomic_store(&wait_error, AETHER_INVALID);
    assert(os_acquire_rwlock_write(lock) == NV_ERR_INVALID_STATE);
    assert(os_cond_acquire_rwlock_read(lock) == NV_OK);
    os_release_rwlock_read(lock);
    os_release_rwlock_read(lock);
    os_free_rwlock(lock);
    os_wait_queue *queue;
    assert(os_alloc_wait_queue(&queue) == NV_OK);
    atomic_store(&wait_error, AETHER_INTERRUPTED);
    os_wait_interruptible(queue);
    assert(atomic_load(&queue->done) == 0);
    os_free_wait_queue(queue);
}

static void *request, *reply;
static unsigned int payload;

static void *consume(void *unused) {
    (void)unused;
    for (unsigned int index = 1; index <= 20000; ++index) {
        assert(os_acquire_semaphore(request) == NV_OK);
        assert(payload == index);
        assert(os_release_semaphore(reply) == NV_OK);
    }
    return NULL;
}

static void semaphore_handoff(void) {
    request = os_alloc_semaphore(0);
    reply = os_alloc_semaphore(0);
    assert(request != NULL && reply != NULL);
    assert(os_cond_acquire_semaphore(request) == NV_ERR_TIMEOUT_RETRY);
    pthread_t consumer;
    assert(pthread_create(&consumer, NULL, consume, NULL) == 0);
    for (unsigned int index = 1; index <= 20000; ++index) {
        payload = index;
        assert(os_release_semaphore(request) == NV_OK);
        assert(os_acquire_semaphore(reply) == NV_OK);
    }
    assert(pthread_join(consumer, NULL) == 0);
    os_free_semaphore(request);
    os_free_semaphore(reply);
}

static atomic_bool writer_started;
static unsigned int protected_value;

static void *write_value(void *lock) {
    atomic_store(&writer_started, true);
    assert(os_acquire_rwlock_write(lock) == NV_OK);
    assert(protected_value == 17);
    protected_value = 23;
    os_release_rwlock_write(lock);
    return NULL;
}

static void writer_waits_for_readers(void) {
    void *lock = os_alloc_rwlock();
    assert(lock != NULL && os_acquire_rwlock_read(lock) == NV_OK);
    protected_value = 17;
    pthread_t writer;
    assert(pthread_create(&writer, NULL, write_value, lock) == 0);
    while (!atomic_load(&writer_started))
        sched_yield();
    while (os_cond_acquire_rwlock_read(lock) == NV_OK) {
        os_release_rwlock_read(lock);
        sched_yield();
    }
    assert(protected_value == 17);
    os_release_rwlock_read(lock);
    assert(pthread_join(writer, NULL) == 0 && protected_value == 23);
    os_free_rwlock(lock);
}

static atomic_uint waiters;

static void *await_completion(void *queue) {
    atomic_fetch_add(&waiters, 1);
    os_wait_uninterruptible(queue);
    assert(payload == 42);
    return NULL;
}

static void completion_broadcast(void) {
    os_wait_queue *queue;
    assert(os_alloc_wait_queue(&queue) == NV_OK);
    pthread_t threads[4];
    for (size_t index = 0; index < 4; ++index)
        assert(pthread_create(&threads[index], NULL, await_completion, queue) ==
               0);
    while (atomic_load(&waiters) != 4)
        sched_yield();
    payload = 42;
    os_wake_up(queue);
    for (size_t index = 0; index < 4; ++index)
        assert(pthread_join(threads[index], NULL) == 0);
    os_wait_uninterruptible(queue);
    os_wait_interruptible(queue);
    os_free_wait_queue(queue);
}

static void *nvlink_contender(void *lock) {
    assert(!nvlink_isLockOwner(lock));
    for (size_t i = 0; i < 10000; ++i) {
        nvlink_acquireLock(lock);
        assert(nvlink_isLockOwner(lock));
        ++protected_value;
        nvlink_releaseLock(lock);
        assert(!nvlink_isLockOwner(lock));
    }
    return NULL;
}

static void nvlink_services(void) {
    void *lock = nvlink_allocLock();
    assert(lock != NULL && !nvlink_isLockOwner(lock));
    nvlink_acquireLock(lock);
    assert(nvlink_isLockOwner(lock) && !nvlink_isLockOwner(NULL));
    protected_value = 0;
    pthread_t threads[4];
    for (size_t i = 0; i < 4; ++i)
        assert(pthread_create(&threads[i], NULL, nvlink_contender, lock) == 0);
    nvlink_releaseLock(lock);
    for (size_t i = 0; i < 4; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    assert(protected_value == 40000);
    nvlink_freeLock(lock);
    nvlink_freeLock(NULL);

    char *text = nvlink_malloc(32);
    assert(text != NULL);
    assert(nvlink_memset(text, 0, 32) == text);
    assert(nvlink_strcpy(text, "nvlink") == text && nvlink_strlen(text) == 6);
    assert(nvlink_strcmp(text, "nvlink") == 0);
    assert(nvlink_memcpy(text + 8, text, 7) == text + 8);
    assert(nvlink_memcmp(text, text + 8, 7) == 0);
    assert(nvlink_snprintf(text, 5, "%u:%s", 42U, "abc") == 6);
    assert(!strcmp(text, "42:a"));
    nvlink_free(text);
    NvU64 reg = 0;
    nvlink_memWr64(&reg, UINT64_C(0xfedcba9876543210));
    assert(nvlink_memRd64(&reg) == UINT64_C(0xfedcba9876543210));
    NvU32 reg32 = 0;
    nvlink_memWr32(&reg32, 0xfedcba98);
    assert(nvlink_memRd32(&reg32) == 0xfedcba98);
    nvlink_assert(1);
    nvlink_sleep(3);
    assert(nvlink_get_platform_time() == UINT64_C(1234567890123));
    assert(nvlink_is_admin() && !nvlink_is_fabric_manager(NULL));
    assert(nvlink_acquire_fabric_mgmt_cap(NULL, 0) == NVL_ERR_NOT_SUPPORTED);
}

int main(void) {
    allocation_failure();
    try_locks();
    failed_waits();
    semaphore_handoff();
    writer_waits_for_readers();
    completion_broadcast();
    nvlink_services();
    assert(atomic_load(&allocations) == 0);
    puts("nvidia: synchronization and allocation cleanup passed");
    return 0;
}
