#include "fscache.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static bool fail_allocation;
void *umalloc(size_t size) { return fail_allocation ? NULL : malloc(size); }
void *ucalloc(size_t n, size_t size) {
    return fail_allocation ? NULL : calloc(n, size);
}
void ufree(void *pointer) { free(pointer); }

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
    fs_metadata_invalidate(&cache, AETHER_FS_CREATE, 2);
    assert(!fs_metadata_get(&cache, AETHER_FS_LOOKUP, 2, "missing", &status,
                            &observed));
    assert(cache.bytes == 0);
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
    puts("metadata cache: alias freshness, negative lookup, namespace and OOM "
         "passed");
    return 0;
}
