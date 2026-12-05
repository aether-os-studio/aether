#include "fscache.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <aether/syscall.h>

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *data,
                               size_t size) {
    (void)offset;
    assert(selector == AETHER_INFO_BASIC &&
           size == sizeof(struct aether_kernel_info));
    *(struct aether_kernel_info *)data =
        (struct aether_kernel_info){.total_pages = 4096, .page_size = 4096};
    return (int64_t)size;
}

static bool fail_allocation;
void *umalloc(size_t size) { return fail_allocation ? NULL : malloc(size); }
void *ucalloc(size_t n, size_t size) {
    return fail_allocation ? NULL : calloc(n, size);
}
void ufree(void *pointer) { free(pointer); }

int64_t aether_memory_create(size_t size, uint32_t protections) {
    assert(protections == (AETHER_PROT_READ | AETHER_PROT_WRITE));
    void *memory = calloc(1, size);
    return memory != NULL ? (intptr_t)memory : AETHER_NO_MEMORY;
}

int aether_memory_copy(aether_handle_t source, uint64_t source_offset,
                       aether_handle_t destination, uint64_t destination_offset,
                       size_t length) {
    memcpy((uint8_t *)(uintptr_t)destination + destination_offset,
           (const uint8_t *)(uintptr_t)source + source_offset, length);
    return AETHER_OK;
}

int main(void) {
    struct fs_metadata_cache cache = {0};
    struct aether_fs_stat first = {.inode = 18, .size = 1}, observed;
    int status;
    fs_metadata_put(&cache, AETHER_FS_LOOKUP, 2, "file", AETHER_OK, &first);
    fs_metadata_put(&cache, AETHER_FS_LOOKUP, 3, "alias", AETHER_OK, &first);
    assert(
        fs_metadata_get(&cache, AETHER_FS_STAT, 18, NULL, &status, &observed));
    assert(status == AETHER_OK && observed.size == 1);
    fs_metadata_invalidate(&cache, AETHER_FS_WRITE, 18);
    assert(!fs_metadata_get(&cache, AETHER_FS_LOOKUP, 2, "file", &status,
                            &observed));
    first.size = 42;
    fs_metadata_put(&cache, AETHER_FS_STAT, 18, NULL, AETHER_OK, &first);
    assert(fs_metadata_get(&cache, AETHER_FS_LOOKUP, 3, "alias", &status,
                           &observed));
    assert(observed.size == 42);
    fs_metadata_put(&cache, AETHER_FS_LOOKUP, 2, "missing", AETHER_NOT_FOUND,
                    NULL);
    assert(fs_metadata_get(&cache, AETHER_FS_LOOKUP, 2, "missing", &status,
                           &observed));
    assert(status == AETHER_NOT_FOUND);
    struct aether_fs_stat library = {.inode = 19, .size = 1024};
    fs_metadata_put(&cache, AETHER_FS_LOOKUP, 4, "library", AETHER_OK,
                    &library);
    fs_metadata_invalidate(&cache, AETHER_FS_CREATE, 2);
    assert(!fs_metadata_get(&cache, AETHER_FS_LOOKUP, 2, "missing", &status,
                            &observed));
    assert(fs_metadata_get(&cache, AETHER_FS_LOOKUP, 4, "library", &status,
                           &observed) &&
           observed.size == 1024);
    assert(!fs_metadata_get(&cache, AETHER_FS_LOOKUP, 3, "alias", &status,
                            &observed));
    fail_allocation = true;
    fs_metadata_put(&cache, AETHER_FS_LOOKUP, 2, "file", AETHER_OK, &first);
    assert(!fs_metadata_get(&cache, AETHER_FS_LOOKUP, 2, "file", &status,
                            &observed));
    fail_allocation = false;
    fs_metadata_put(&cache, AETHER_FS_LOOKUP, 2, "file", AETHER_OK, &first);
    fs_metadata_invalidate(&cache, AETHER_FS_CHMOD, 18);
    assert(!fs_metadata_get(&cache, AETHER_FS_LOOKUP, 2, "file", &status,
                            &observed));
    fs_metadata_clear(&cache);
    assert(cache.limit == 128 * 1024);
    for (uint64_t inode = 100; inode < 10000; ++inode) {
        first.inode = inode;
        fs_metadata_put(&cache, AETHER_FS_STAT, inode, NULL, AETHER_OK, &first);
        assert(cache.bytes <= cache.limit + sizeof(first));
    }
    fs_metadata_clear(&cache);
    puts("metadata cache: alias freshness, negative lookup, namespace and OOM "
         "passed");
    struct fs_data_cache data = {0};
    char source[] = "before unplug", target[sizeof(source)];
    size_t actual;
    fs_data_fill(&data, 18, 0, sizeof(source), sizeof(source),
                 (uintptr_t)source, 0);
    assert(fs_data_read(&data, 18, 0, sizeof(target), (uintptr_t)target, 0,
                        &actual));
    assert(actual == sizeof(source) && !memcmp(source, target, actual));
    fs_data_clear(&data);
    assert(!fs_data_read(&data, 18, 0, sizeof(target), (uintptr_t)target, 0,
                         &actual));
    free((void *)(uintptr_t)data.memory);
    free(data.pages);
    free(data.slots);
    return 0;
}
