#include <arch/platform.h>
#include <kernel/page.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#define TEST_POOL_SIZE (48 * 1024 * 1024)
#define TEST_WORKERS 8

unsigned char *test_memory;

static void *worker(void *argument) {
    uintptr_t worker_id = (uintptr_t)argument;
    for (unsigned int iteration = 0; iteration < 2000; ++iteration) {
        unsigned int order = (iteration + (unsigned int)worker_id) % 5;
        uint64_t *allocation = page_alloc(order);
        assert(allocation != NULL);
        size_t size = (size_t)PAGE_SIZE << order;
        assert((virt_to_phys(allocation) & (size - 1)) == 0);
        assert(page_allocation_size(allocation) == size);
        for (size_t index = 0; index < size / sizeof(uint64_t); index += 31) {
            assert(allocation[index] == 0);
            allocation[index] = (worker_id << 32) | iteration;
        }
        for (size_t index = 0; index < size / sizeof(uint64_t); index += 31)
            assert(allocation[index] == ((worker_id << 32) | iteration));
        assert(!page_free((char *)allocation + 1));
        if (order != 0)
            assert(!page_free((char *)allocation + PAGE_SIZE));
        assert(page_free(allocation));
    }
    return NULL;
}

int main(void) {
    test_memory = aligned_alloc((size_t)PAGE_SIZE, TEST_POOL_SIZE);
    assert(test_memory != NULL);
    memset(test_memory, 0xcc, TEST_POOL_SIZE);
    assert(page_alloc(0) == NULL);
    assert(!page_free(test_memory));
    struct boot_info info = {0};
    struct boot_region image = {TEST_PHYSICAL_BASE + 0x80000, 0x20000};
    assert(!page_init(&info, image));
    info.memory_count = 2;
    info.memory[0] =
        (struct boot_region){TEST_PHYSICAL_BASE + 1, 16 * 1024 * 1024 - 1};
    info.memory[1] = info.memory[0];
    assert(!page_init(&info, image));
    info.memory[1] = (struct boot_region){TEST_PHYSICAL_BASE + 32 * 1024 * 1024,
                                          16 * 1024 * 1024};
    info.firmware.base = TEST_PHYSICAL_BASE + 0x100000;
    info.firmware.size = 8192;
    info.reserved_count = 2;
    info.reserved[0] =
        (struct boot_region){TEST_PHYSICAL_BASE + 0x200000, 0x90000};
    info.reserved[1] = (struct boot_region){UINT64_MAX - 1, 4096};
    assert(!page_init(&info, image));
    info.reserved[1] =
        (struct boot_region){TEST_PHYSICAL_BASE + 0x280000, 0x40000};
    assert(page_init(&info, image));
    assert(!page_init(&info, image));
    assert(!page_free(phys_to_virt(image.base)));
    assert(!page_free(phys_to_virt(info.firmware.base)));
    assert(page_alloc(28) == NULL);
    size_t initial = page_available();
    assert(initial > 7000 && initial < 8192);
    pthread_t threads[TEST_WORKERS];
    for (uintptr_t index = 0; index < TEST_WORKERS; ++index)
        assert(pthread_create(&threads[index], NULL, worker, (void *)index) ==
               0);
    for (size_t index = 0; index < TEST_WORKERS; ++index)
        assert(pthread_join(threads[index], NULL) == 0);
    assert(page_available() == initial);
    void **allocations = calloc(initial, sizeof(void *));
    assert(allocations != NULL);
    for (size_t index = 0; index < initial; ++index) {
        void *allocation = page_alloc(0);
        assert(allocation != NULL);
        allocations[index] = allocation;
        uint64_t physical = virt_to_phys(allocation);
        assert(physical < image.base || physical >= image.base + image.size);
        assert(physical < info.firmware.base ||
               physical >= info.firmware.base + info.firmware.size);
        for (size_t reserved = 0; reserved < info.reserved_count; ++reserved)
            assert(physical < info.reserved[reserved].base ||
                   physical >= info.reserved[reserved].base +
                                   info.reserved[reserved].size);
    }
    assert(page_alloc(0) == NULL);
    assert(page_available() == 0);
    for (size_t index = initial; index != 0; --index) {
        assert(page_free(allocations[index - 1]));
        assert(!page_free(allocations[index - 1]));
    }
    assert(page_available() == initial);
    void *large = page_alloc(11);
    assert(large != NULL);
    assert((virt_to_phys(large) & ((PAGE_SIZE << 11) - 1)) == 0);
    assert(page_free(large));
    free(allocations);
    free(test_memory);
    puts("PAGE TEST PASS: reservations, alignment, 8-thread stress, "
         "exhaustion, coalescing");
    return 0;
}
