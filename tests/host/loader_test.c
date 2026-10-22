#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../posix/loader.c"

static uint8_t file[1024 * 1024];
static uint8_t *staging;
static size_t staged, read_end, committed;
static bool oom;

static int read_file(void *context, uint64_t inode, uint64_t offset,
                     aether_handle_t memory, uint64_t memory_offset,
                     size_t length, size_t *actual) {
    (void)context;
    assert(inode == 42 && offset + length <= sizeof(file));
    assert(memory == 1 && memory_offset + length <= staged);
    /* Real filesystems are allowed to return short successful reads. */
    *actual = length < 173 ? length : 173;
    memcpy(staging + memory_offset, file + offset, *actual);
    if (offset + *actual > read_end)
        read_end = offset + *actual;
    return AETHER_OK;
}
static const struct posix_filesystem filesystem = {.read = read_file};
const struct posix_filesystem *posix_vfs_owner(uint64_t inode, void **context) {
    assert(inode == 42);
    *context = NULL;
    return &filesystem;
}
const struct posix_volume *posix_vfs_volume_of(const uint8_t *data) {
    (void)data;
    return NULL;
}
void posix_vfs_release_volume(const struct posix_volume *volume) {
    (void)volume;
}
int64_t aether_memory_create(size_t size, uint32_t access) {
    (void)access;
    staged = size;
    staging = calloc(1, size);
    assert(staging != NULL);
    return 1;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, size_t size, uint32_t access) {
    (void)space;
    (void)access;
    assert(memory == 1 && offset == 0 && size == staged);
    return (int64_t)(uintptr_t)staging;
}
int aether_memory_copy(aether_handle_t source, uint64_t first,
                       aether_handle_t target, uint64_t second, size_t length) {
    assert(source == 1 && target == 1 && first == second &&
           first + length <= staged);
    committed += length;
    return oom ? AETHER_NO_MEMORY : AETHER_OK;
}
int aether_memory_read(aether_handle_t memory, uint64_t offset,
                       void *destination, size_t length) {
    assert(memory == 1 && offset + length <= staged);
    memcpy(destination, staging + offset, length);
    return AETHER_OK;
}
int aether_memory_write(aether_handle_t memory, uint64_t offset,
                        const void *source, size_t length) {
    assert(memory == 1 && offset + length <= staged);
    memcpy(staging + offset, source, length);
    return AETHER_OK;
}
int aether_protect(aether_handle_t space, uint64_t address, size_t length,
                   uint32_t access) {
    (void)space;
    assert(address == (uintptr_t)staging && length == staged &&
           access == AETHER_PROT_READ);
    return AETHER_OK;
}
int aether_memory_seal(aether_handle_t memory) {
    assert(memory == 1);
    return 0;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t size) {
    (void)space;
    assert(address == (uintptr_t)staging && size == staged);
    return 0;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle == 1);
    free(staging);
    staging = NULL;
    staged = 0;
    return 0;
}
int64_t aether_memory_view(aether_handle_t memory, uint64_t offset,
                           uint64_t length, uint64_t total, uint64_t prefix,
                           uint32_t access) {
    (void)memory;
    (void)offset;
    (void)length;
    (void)total;
    (void)prefix;
    (void)access;
    return AETHER_NOT_SUPPORTED;
}
int64_t posix_vfs_image_view(const void *data, size_t length, size_t total,
                             size_t prefix, uint32_t access) {
    (void)data;
    (void)length;
    (void)total;
    (void)prefix;
    (void)access;
    return AETHER_NOT_SUPPORTED;
}
int posix_resolve(const struct posix_process *process, const char *path,
                  bool follow, struct aether_archive_entry *entry,
                  char canonical[AETHER_POSIX_PATH_MAX]) {
    (void)process;
    (void)path;
    (void)follow;
    (void)entry;
    (void)canonical;
    return AETHER_NOT_FOUND;
}
uint32_t posix_vfs_mount_flags(const char *path) {
    (void)path;
    return 0;
}
bool posix_credential_access(const struct posix_process *process,
                             const struct aether_archive_entry *entry,
                             uint32_t access) {
    (void)process;
    (void)entry;
    (void)access;
    return true;
}
static void put(uint8_t *bytes, uint64_t value, size_t count) {
    for (size_t i = 0; i < count; ++i)
        bytes[i] = (uint8_t)(value >> (i * 8));
}
int main(void) {
    memset(file, 0xa5, sizeof(file));
    memcpy(file, "\177ELF\002\001\001", 7);
    put(file + 32, 64, 8);
    put(file + 52, 64, 2);
    put(file + 54, 56, 2);
    put(file + 56, 2, 2);
    put(file + 64, 1, 4);
    put(file + 72, 0, 8);
    put(file + 96, 65536, 8);
    put(file + 120, 1, 4);
    put(file + 128, 131072, 8);
    put(file + 152, 5000, 8);
    struct aether_archive_entry entry = {.identifier = 42,
                                         .size = sizeof(file)};
    struct posix_loader loader = {0};
    const void *data;
    size_t size;
    assert(posix_loader_init(4096) == 0);
    assert(fetch(&loader, &entry, &data, &size) == AETHER_OK);
    assert(size == 136072 && staged == 139264 && read_end == size);
    assert(committed == size && memcmp(data, file, size) == 0);
    posix_loader_release(&loader);
    assert(staging == NULL);
    oom = true;
    read_end = committed = 0;
    assert(fetch(&loader, &entry, &data, &size) == AETHER_NO_MEMORY);
    assert(read_end == 176 && committed == 65536);
    posix_loader_release(&loader);
    oom = false;
    put(file + 128, UINT64_MAX, 8);
    assert(fetch(&loader, &entry, &data, &size) == AETHER_INVALID &&
           staging == NULL);
    put(file + 56, 129, 2);
    assert(fetch(&loader, &entry, &data, &size) == AETHER_INVALID);
    puts("ELF runtime staging: short reads, debug tail exclusion, bounds and "
         "OOM passed");
}
