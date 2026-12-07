#include "host-sync.h"
#include "host-thread.h"
#include <aether/ipc.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

struct lkl_sem {
    atomic_uint count;
};

struct lkl_mutex {
    struct ulock lock;
    bool recursive;
    atomic_uintptr_t owner;
    unsigned int depth;
};

struct lkl_sem *aether_lkl_sem_alloc(int count) {
    if (count < 0)
        return NULL;
    struct lkl_sem *sem = ucalloc(1, sizeof(*sem));
    if (sem)
        atomic_store(&sem->count, (unsigned int)count);
    return sem;
}

void aether_lkl_sem_free(struct lkl_sem *sem) { ufree(sem); }

void aether_lkl_sem_up(struct lkl_sem *sem) {
    atomic_fetch_add_explicit(&sem->count, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&sem->count, 1);
}

void aether_lkl_sem_down(struct lkl_sem *sem) {
    for (;;) {
        unsigned int count = atomic_load(&sem->count);
        while (count) {
            if (atomic_compare_exchange_weak(&sem->count, &count, count - 1))
                return;
        }
        (void)aether_futex_wait((const uint32_t *)&sem->count, 0,
                                AETHER_WAIT_FOREVER);
    }
}

struct lkl_mutex *aether_lkl_mutex_alloc(int recursive) {
    struct lkl_mutex *mutex = ucalloc(1, sizeof(*mutex));
    if (mutex)
        mutex->recursive = recursive != 0;
    return mutex;
}

void aether_lkl_mutex_free(struct lkl_mutex *mutex) { ufree(mutex); }

void aether_lkl_mutex_lock(struct lkl_mutex *mutex) {
    if (!mutex->recursive) {
        ulock_lock(&mutex->lock);
        return;
    }
    uintptr_t owner = (uintptr_t)aether_lkl_thread_self();
    if (atomic_load_explicit(&mutex->owner, memory_order_relaxed) != owner) {
        ulock_lock(&mutex->lock);
        atomic_store_explicit(&mutex->owner, owner, memory_order_relaxed);
    }
    ++mutex->depth;
}

void aether_lkl_mutex_unlock(struct lkl_mutex *mutex) {
    if (mutex->recursive) {
        if (--mutex->depth)
            return;
        atomic_store_explicit(&mutex->owner, 0, memory_order_relaxed);
    }
    ulock_unlock(&mutex->lock);
}

unsigned long long aether_lkl_time(void) {
    return (unsigned long long)aether_clock(AETHER_CLOCK_MONOTONIC);
}

void aether_lkl_print(const char *text, int length) {
    while (length > 0) {
        size_t n = 0;
        while (n < (size_t)length && n < AETHER_LOG_LIMIT && text[n] != '\n')
            ++n;
        if (n)
            (void)aether_log_print(AETHER_LOG_INFO, text, n);
        if (n < (size_t)length && text[n] == '\n')
            ++n;
        text += n;
        length -= (int)n;
    }
}

void aether_lkl_panic(void) {
    const char message[] = "LKL host panic";
    (void)aether_log_print(AETHER_LOG_ERROR, message, sizeof(message) - 1);
    aether_program_exit(AETHER_FAULT);
}

static size_t rounded_size(lkl_ulong_t size) {
    static atomic_uint page_size;
    unsigned int page = atomic_load_explicit(&page_size, memory_order_relaxed);
    if (!page) {
        struct aether_kernel_info info;
        if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
            sizeof(info))
            return 0;
        page = info.page_size;
        atomic_store_explicit(&page_size, page, memory_order_relaxed);
    }
    return page && size <= SIZE_MAX - (page - 1)
               ? (size + page - 1) & ~((size_t)page - 1)
               : 0;
}

static void *map_pages(void *address, lkl_ulong_t size, uint32_t protections) {
    size_t bytes = rounded_size(size);
    if (!bytes)
        return NULL;
    int64_t result = aether_map(&(struct aether_map_options){
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags = AETHER_MAP_ANONYMOUS | (address ? AETHER_MAP_FIXED : 0),
        .hint = (uintptr_t)address,
        .length = bytes,
        .protections = protections});
    return result < 0 ? NULL : (void *)(uintptr_t)result;
}

void *aether_lkl_page_alloc(lkl_ulong_t size) {
    return map_pages(NULL, size, AETHER_PROT_READ | AETHER_PROT_WRITE);
}

void aether_lkl_page_free(void *address, lkl_ulong_t size) {
    (void)aether_lkl_munmap(address, size);
}

uint32_t aether_lkl_protections(enum lkl_prot prot) {
    return (prot & LKL_PROT_READ ? AETHER_PROT_READ : 0) |
           (prot & LKL_PROT_WRITE ? AETHER_PROT_WRITE : 0) |
           (prot & LKL_PROT_EXEC ? AETHER_PROT_EXECUTE : 0);
}

void *aether_lkl_mmap(void *address, lkl_ulong_t size, enum lkl_prot prot) {
    return address ? map_pages(address, size, aether_lkl_protections(prot))
                   : NULL;
}

int aether_lkl_munmap(void *address, lkl_ulong_t size) {
    size_t bytes = rounded_size(size);
    return bytes && aether_unmap(0, (uintptr_t)address, bytes) == AETHER_OK
               ? 0
               : -1;
}
