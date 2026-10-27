#include <arch/platform.h>
#include <kernel/page.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_POOL_SIZE (48 * 1024 * 1024)
#define TEST_WORKERS 8

unsigned char *test_memory;

static void archive_test(unsigned int variant) {
    struct boot_info info = {0};
    info.memory_count = 1;
    info.memory[0] = (struct boot_region){TEST_PHYSICAL_BASE, TEST_POOL_SIZE};
    struct boot_region image = {TEST_PHYSICAL_BASE + 0x80000, 0x20000};
    info.initramfs =
        (struct boot_region){TEST_PHYSICAL_BASE + 0x400000, PAGE_SIZE + 17};
    if (variant == 1)
        ++info.initramfs.base;
    if (variant == 2) {
        info.reserved_count = 1;
        info.reserved[0] = info.initramfs;
    }
    if (variant == 3) {
        info.firmware.base = info.initramfs.base + info.initramfs.size;
        info.firmware.size = 1;
    }
    if (variant == 4) {
        info.reserved_count = 1;
        info.reserved[0] =
            (struct boot_region){info.initramfs.base + info.initramfs.size, 1};
    }
    if (variant == 5)
        image = (struct boot_region){info.initramfs.base + info.initramfs.size,
                                     PAGE_SIZE};
    if (variant == 6) {
        info.initramfs.base = TEST_PHYSICAL_BASE + TEST_POOL_SIZE - PAGE_SIZE;
        info.initramfs.size = 17;
        info.memory[0].size -= PAGE_SIZE - 17;
    }
    unsigned char *data = phys_to_virt(info.initramfs.base);
    assert(page_init(&info, image));
    size_t available = page_available(), total = page_total();
    assert(!page_take_initramfs(info.initramfs.base, info.initramfs.size - 1));
    assert(!page_take_initramfs(info.initramfs.base + PAGE_SIZE,
                                info.initramfs.size));
    assert(!page_free(data));
    bool adopted =
        page_take_initramfs(info.initramfs.base, info.initramfs.size);
    assert(adopted == (variant == 0));
    assert(page_available() == available);
    assert(page_total() == total);
    assert(total == available + (adopted ? 2 : 0));
    assert(!page_take_initramfs(info.initramfs.base, info.initramfs.size));
    for (size_t index = 0; index < info.initramfs.size; ++index)
        assert(data[index] == 0xcc);
    if (adopted) {
        assert(page_allocation_size(data) == PAGE_SIZE);
        assert(page_allocation_size(data + PAGE_SIZE) == PAGE_SIZE);
        assert(page_free(data));
        assert(!page_free(data));
        assert(page_free(data + PAGE_SIZE));
        assert(page_available() == available + 2);
    }
}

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
    for (unsigned int variant = 0; variant < 7; ++variant) {
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            archive_test(variant);
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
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
    void *shared = page_alloc(0);
    assert(shared != NULL && page_references(shared) == 1);
    assert(page_retain(shared) && page_references(shared) == 2);
    assert(page_free(shared) && page_references(shared) == 1);
    assert(page_available() == initial - 1);
    assert(page_free(shared) && page_references(shared) == 0);
    assert(!page_retain(shared) && page_available() == initial);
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
    /* A bound below all RAM fails; one at the first region stays inside it. */
    uint64_t bound = TEST_PHYSICAL_BASE + 16 * 1024 * 1024;
    assert(page_alloc_below(0, TEST_PHYSICAL_BASE) == NULL);
    size_t below = 0;
    for (void *block; (block = page_alloc_below(4, bound)) != NULL; ++below) {
        assert(virt_to_phys(block) + (PAGE_SIZE << 4) <= bound);
        allocations[below] = block;
    }
    assert(below > 0);
    void *above = page_alloc(4);
    assert(above != NULL && virt_to_phys(above) >= bound);
    assert(page_free(above));
    while (below != 0)
        assert(page_free(allocations[--below]));
    assert(page_available() == initial);
    free(allocations);
    free(test_memory);
    puts("PAGE TEST PASS: archive ownership, reservations, alignment, 8-thread "
         "stress, "
         "exhaustion, coalescing");
    return 0;
}
