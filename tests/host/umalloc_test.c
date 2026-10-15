#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <aether/syscall.h>
#include <aether/lock.h>
#include <aether/umalloc.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static size_t live_bytes;
int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *data,
                               size_t size) {
    (void)offset;
    assert(selector == AETHER_INFO_BASIC &&
           size == sizeof(struct aether_kernel_info));
    *(struct aether_kernel_info *)data =
        (struct aether_kernel_info){.page_size = 4096};
    return (int64_t)size;
}
int64_t aether_memory_create(size_t size, uint32_t protections) {
    (void)protections;
    return (int64_t)size;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, size_t size, uint32_t protections) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)protections;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(data != MAP_FAILED);
    live_bytes += size;
    return (int64_t)(uintptr_t)data;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    (void)space;
    assert(munmap((void *)(uintptr_t)address, size) == 0);
    live_bytes -= size;
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle);
    return AETHER_OK;
}
void ulock_lock(struct ulock *unused) {
    (void)unused;
    assert(pthread_mutex_lock(&lock) == 0);
}
void ulock_unlock(struct ulock *unused) {
    (void)unused;
    assert(pthread_mutex_unlock(&lock) == 0);
}

static void *exercise(void *unused) {
    (void)unused;
    for (size_t round = 0; round < 128; ++round) {
        unsigned char *data = umalloc(128 * 1024), *small = umalloc(64);
        assert(data && small);
        data[0] = 37;
        data[128 * 1024 - 1] = 73;
        small[0] = 91;
        data = urealloc(data, 256 * 1024);
        assert(data && data[0] == 37 && data[128 * 1024 - 1] == 73 &&
               small[0] == 91);
        ufree(data);
        ufree(small);
    }
    return NULL;
}
int main(void) {
    /* Free chunks from the head, middle and tail; retain neighbours' data. */
    unsigned char *a = umalloc(100000), *b = umalloc(150000),
                  *c = umalloc(200000);
    assert(a && b && c);
    a[99999] = 19;
    c[199999] = 31;
    ufree(b);
    assert(a[99999] == 19 && c[199999] == 31);
    ufree(c);
    ufree(a);
    assert(live_bytes == 0);
    pthread_t threads[4];
    for (size_t i = 0; i < 4; ++i)
        assert(pthread_create(&threads[i], NULL, exercise, NULL) == 0);
    for (size_t i = 0; i < 4; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    struct umalloc_stats stats;
    umalloc_stats(&stats);
    assert(stats.in_use == 0 && stats.blocks == 0 && stats.mapped <= 65536 &&
           stats.mapped == live_bytes);
    puts("umalloc: concurrent reuse and resident chunk reclamation passed");
    return 0;
}
