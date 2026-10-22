#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <aether/syscall.h>
#include <aether/lock.h>
#include <aether/umalloc.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static size_t live_bytes;
static size_t allocation_attempts;
static int reject_allocations;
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
    ++allocation_attempts;
    if (reject_allocations)
        return AETHER_NO_MEMORY;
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

static void fragmented(void) {
    unsigned char *blocks[512];
    size_t sizes[512];
    for (size_t index = 0; index < 512; ++index) {
        sizes[index] = 16 + (index * 37 % 2048);
        blocks[index] = umalloc(sizes[index]);
        assert(blocks[index]);
        memset(blocks[index], (int)(index % 251), sizes[index]);
    }
    for (size_t index = 1; index < 512; index += 2) {
        ufree(blocks[index]);
        blocks[index] = NULL;
    }
    for (size_t index = 0; index < 512; index += 2) {
        size_t size = index % 4 == 0 ? 16 : sizes[index] + 3072;
        unsigned char *changed = urealloc(blocks[index], size);
        assert(changed && (uintptr_t)changed % 16 == 0);
        size_t kept = size < sizes[index] ? size : sizes[index];
        for (size_t at = 0; at < kept; ++at)
            assert(changed[at] == index % 251);
        memset(changed, (int)(index % 251), size);
        blocks[index] = changed;
        sizes[index] = size;
    }
    for (size_t index = 512; index-- != 0;) {
        if (blocks[index] == NULL)
            continue;
        for (size_t at = 0; at < sizes[index]; ++at)
            assert(blocks[index][at] == index % 251);
        ufree(blocks[index]);
    }
}

static void overflow(void) {
    size_t before = allocation_attempts;
    reject_allocations = 1;
    for (size_t offset = 0; offset < 4096; ++offset)
        assert(umalloc(SIZE_MAX - offset) == NULL);
    assert(ucalloc(SIZE_MAX, 2) == NULL);
    assert(urealloc(NULL, SIZE_MAX - 128) == NULL);
    reject_allocations = 0;
    assert(allocation_attempts == before);
}

static void reuse_benchmark(void) {
    unsigned char *blocks[20000];
    size_t count = 0;
    for (; count < 16000; ++count) {
        blocks[count] = umalloc(64);
        assert(blocks[count]);
        blocks[count][0] = (unsigned char)count;
    }
    size_t before = live_bytes;
    for (;;) {
        unsigned char *block = umalloc(64);
        assert(block);
        if (live_bytes > before) {
            ufree(block);
            break;
        }
        assert(count < 20000);
        blocks[count] = block;
        blocks[count][0] = (unsigned char)count;
        ++count;
    }
    ufree(blocks[0]);
    struct timespec start, end;
    assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    for (size_t round = 0; round < 2000; ++round) {
        unsigned char *block = umalloc(64);
        assert(block);
        memset(block, 0x5a, 64);
        ufree(block);
    }
    assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    int64_t elapsed = (int64_t)(end.tv_sec - start.tv_sec) * 1000000000 +
                      end.tv_nsec - start.tv_nsec;
    printf("umalloc: 2000 reuses beside %zu live blocks took %lld us\n",
           count - 1, (long long)(elapsed / 1000));
    for (size_t index = 1; index < count; ++index) {
        assert(blocks[index][0] == (unsigned char)index);
        ufree(blocks[index]);
    }
}

static void mixed_sizes(void) {
    enum { COUNT = 12000 };
    unsigned char *small[COUNT], *large[COUNT];
    for (size_t i = 0; i < COUNT; ++i) {
        small[i] = umalloc(128);
        large[i] = umalloc(4160);
        assert(small[i] && large[i]);
        large[i][4159] = (unsigned char)i;
    }
    for (size_t i = 0; i < COUNT; ++i)
        ufree(small[i]);
    struct timespec start, end;
    assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    for (size_t i = 0; i < COUNT; ++i) {
        small[i] = umalloc(4160);
        assert(small[i] && large[i][4159] == (unsigned char)i);
        small[i][4159] = (unsigned char)(i + 1);
    }
    assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    printf("umalloc: %u large allocations beside small holes took %lld us\n",
           COUNT,
           (long long)((end.tv_sec - start.tv_sec) * 1000000 +
                       (end.tv_nsec - start.tv_nsec) / 1000));
    for (size_t i = COUNT; i-- != 0;) {
        assert(small[i][4159] == (unsigned char)(i + 1));
        ufree(large[i]);
        ufree(small[i]);
    }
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
    overflow();
    fragmented();
    reuse_benchmark();
    mixed_sizes();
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
