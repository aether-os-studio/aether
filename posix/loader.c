#include "loader.h"
#include "credential.h"
#include "files.h"
#include "vfs.h"
#include <aether/string.h>
#include <aether/syscall.h>

static uint32_t page;

int posix_loader_init(uint32_t page_size) {
    page = page_size;
    return AETHER_OK;
}

void posix_loader_release(struct posix_loader *loader) {
    for (size_t index = 0; index < loader->count; ++index) {
        if (loader->files[index].mapping != 0)
            (void)aether_unmap(0, loader->files[index].mapping,
                               loader->files[index].size);
        if (loader->files[index].memory != 0)
            (void)aether_destroy_handle(loader->files[index].memory);
        if (loader->files[index].volume != NULL)
            posix_vfs_release_volume(loader->files[index].volume);
    }
    loader->count = 0;
}

static uint64_t little(const uint8_t *bytes, size_t count) {
    uint64_t value = 0;
    for (size_t index = 0; index < count; ++index)
        value |= (uint64_t)bytes[index] << (index * 8);
    return value;
}

static int read_exact(const struct posix_filesystem *driver, void *context,
                      uint64_t inode, uint64_t offset, aether_handle_t memory,
                      uint64_t memory_offset, size_t length) {
    for (size_t done = 0; done < length;) {
        size_t actual = 0;
        size_t wanted = length - done;
        if (wanted > AETHER_POSIX_TRANSFER_MAX)
            wanted = AETHER_POSIX_TRANSFER_MAX;
        int result = driver->read(context, inode, offset + done, memory,
                                  memory_offset + done, wanted, &actual);
        if (result != AETHER_OK)
            return result;
        if (actual == 0 || actual > wanted)
            return AETHER_INVALID;
        done += actual;
    }
    return AETHER_OK;
}

/* Debug information and section tables are not part of the executable image.
 * Keep file offsets intact, but stop staging after the last runtime byte. */
static int runtime_size(const struct posix_filesystem *driver, void *context,
                        const struct aether_archive_entry *entry,
                        size_t *length) {
    uint8_t header[64], headers[128 * 56];
    if (entry->size < sizeof(header))
        return AETHER_INVALID;
    size_t scratch_size = (sizeof(headers) + page - 1) & ~((size_t)page - 1);
    int64_t scratch = aether_memory_create(scratch_size, AETHER_PROT_READ |
                                                             AETHER_PROT_WRITE);
    if (scratch < 0)
        return (int)scratch;
    int result = read_exact(driver, context, entry->identifier, 0,
                            (aether_handle_t)scratch, 0, sizeof(header));
    if (result == AETHER_OK)
        result = aether_memory_read((aether_handle_t)scratch, 0, header,
                                    sizeof(header));
    if (result != AETHER_OK)
        goto done;
    if (memcmp(header, "\177ELF\002\001\001", 7) != 0) {
        result = AETHER_NOT_SUPPORTED;
        goto done;
    }
    uint64_t offset = little(header + 32, 8);
    size_t count = (size_t)little(header + 56, 2);
    if (little(header + 52, 2) != 64 || little(header + 54, 2) != 56 ||
        count == 0 || count > 128 || offset > entry->size ||
        count * 56 > entry->size - offset) {
        result = AETHER_INVALID;
        goto done;
    }
    result = read_exact(driver, context, entry->identifier, offset,
                        (aether_handle_t)scratch, 0, count * 56);
    if (result == AETHER_OK)
        result = aether_memory_read((aether_handle_t)scratch, 0, headers,
                                    count * 56);
    if (result != AETHER_OK)
        goto done;
    uint64_t end = offset + count * 56;
    if (end < sizeof(header))
        end = sizeof(header);
    for (size_t index = 0; index < count; ++index) {
        const uint8_t *item = headers + index * 56;
        uint64_t type = little(item, 4);
        if (type != 1 && type != 2 && type != 3 && type != 7)
            continue;
        uint64_t first = little(item + 8, 8), size = little(item + 32, 8);
        if (first > entry->size || size > entry->size - first) {
            result = AETHER_INVALID;
            goto done;
        }
        if (size != 0 && first + size > end)
            end = first + size;
    }
    *length = (size_t)end;
done:
    (void)aether_destroy_handle((aether_handle_t)scratch);
    return result;
}

/* A file whose bytes are in an image the server holds -- an initramfs entry or
 * a tmpfs file -- needs nothing fetched: its bytes are handed over where they
 * lie. */
static int fetch(void *context, const struct aether_archive_entry *entry,
                 const void **data, size_t *size) {
    struct posix_loader *loader = context;
    if (loader->count == POSIX_LOADER_FILES)
        return AETHER_LIMIT;
    const struct posix_volume *volume = posix_vfs_volume_of(entry->data);
    if (volume != NULL) {
        loader->files[loader->count++].volume = volume;
        *data = entry->data;
        *size = entry->size;
        return AETHER_OK;
    }
    void *driver_context;
    const struct posix_filesystem *driver =
        posix_vfs_owner(entry->identifier, &driver_context);
    if (driver == NULL || driver->read == NULL)
        return AETHER_NOT_SUPPORTED;
    size_t runtime;
    int result = runtime_size(driver, driver_context, entry, &runtime);
    if (result != AETHER_OK)
        return result;
    /* Rounded up to a page and never zero: a memory object is what the bytes
     * are read into, and one that is empty is not a mapping. */
    if (runtime > SIZE_MAX - (page - 1U))
        return AETHER_INVALID;
    size_t need = (runtime + page - 1) & ~((size_t)page - 1);
    if (need == 0)
        need = page;
    int64_t memory =
        aether_memory_create(need, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t mapping = aether_map_any(0, (uint64_t)memory, 0, need,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return (int)mapping;
    }
    size_t index = loader->count++;
    loader->files[index].memory = (aether_handle_t)memory;
    loader->files[index].mapping = (uintptr_t)mapping;
    loader->files[index].size = need;
    uint8_t *destination = (uint8_t *)(uintptr_t)mapping;
    size_t offset = 0;
    while (offset < runtime) {
        size_t want = runtime - offset;
        if (want > AETHER_POSIX_TRANSFER_MAX)
            want = AETHER_POSIX_TRANSFER_MAX;
        result = aether_memory_copy((uint64_t)memory, offset, (uint64_t)memory,
                                    offset, want);
        if (result != AETHER_OK)
            return result;
        result = read_exact(driver, driver_context, entry->identifier, offset,
                            (aether_handle_t)memory, offset, want);
        if (result != AETHER_OK)
            return result;
        offset += want;
    }
    /* Share the resident staging pages with the child instead of holding both
     * a full file copy and a second copy of every ELF segment during exec. */
    result = aether_protect(0, (uint64_t)mapping, need, AETHER_PROT_READ);
    if (result == AETHER_OK)
        result = aether_memory_seal((aether_handle_t)memory);
    if (result != AETHER_OK)
        return result;
    *data = destination;
    *size = runtime;
    return AETHER_OK;
}

/* A path on its way to being run, resolved and checked. */
static int loader_resolve(void *context, const char *path,
                          struct aether_archive_entry *entry, char *canonical) {
    int result = posix_resolve(context, path, true, entry, canonical);
    if (result != AETHER_OK)
        return result;
    /* Asked of the resolved path rather than the one written: a mount is a
     * property of where the file is, not of how a program spelled the way
     * there, and "../" would otherwise be a way around it. */
    if ((posix_vfs_mount_flags(canonical) & AETHER_POSIX_MOUNT_NOEXEC) != 0)
        return AETHER_DENIED;
    /* The executable bit is asked for here, and a `#!` line does not stand in
     * for it: Unix runs a script that is executable and refuses one that is
     * not, whatever the interpreter would have done with it. */
    if ((entry->mode & 0170000U) != 0100000U ||
        !posix_credential_access(context, entry, POSIX_ACCESS_EXECUTE))
        return AETHER_DENIED;
    return AETHER_OK;
}

int posix_loader_setid(const struct posix_process *process, const char *path,
                       struct posix_setid *asked) {
    struct aether_archive_entry entry;
    char canonical[AETHER_POSIX_PATH_MAX];
    int result =
        loader_resolve((void *)(uintptr_t)process, path, &entry, canonical);
    if (result != AETHER_OK)
        return result;
    /* A mount made `nosuid` is a promise that the bits *below* it do not count,
     * and the path is asked rather than the file for the same reason the noexec
     * question is asked that way: a mount is a property of where a file is and
     * not of how a program spelled the way there. */
    if ((posix_vfs_mount_flags(canonical) & AETHER_POSIX_MOUNT_NOSUID) != 0)
        return AETHER_OK;
    *asked = (struct posix_setid){
        .uid = entry.uid,
        .gid = entry.gid,
        .user = (entry.mode & 04000U) != 0,
        /* The group bit counts only when the file is also executable by its
           group, which is the reading Linux gives the same bit. */
        .group = (entry.mode & 02010U) == 02010U};
    return AETHER_OK;
}

static int loader_open(void *context, const char *path, const void **data,
                       size_t *size) {
    struct aether_archive_entry entry;
    char canonical[AETHER_POSIX_PATH_MAX];
    struct posix_loader *loader = context;
    int result = loader_resolve((void *)(uintptr_t)loader->process, path,
                                &entry, canonical);
    if (result != AETHER_OK)
        return result;
    return fetch(context, &entry, data, size);
}

/* The first bytes of a file that is about to be run, and no more of it than the
 * caller asked for. */
int posix_loader_head(const struct posix_process *process, const char *path,
                      uint8_t *bytes, size_t room, size_t *length) {
    *length = 0;
    if (bytes == NULL || room == 0)
        return AETHER_INVALID;
    struct aether_archive_entry entry;
    char canonical[AETHER_POSIX_PATH_MAX];
    int result =
        loader_resolve((void *)(uintptr_t)process, path, &entry, canonical);
    if (result != AETHER_OK)
        return result;
    size_t want = (size_t)entry.size < room ? (size_t)entry.size : room;
    const struct posix_volume *volume = posix_vfs_volume_of(entry.data);
    if (volume != NULL) {
        uintptr_t base = (uintptr_t)volume->data;
        uintptr_t data = (uintptr_t)entry.data;
        uint64_t offset = data >= base ? data - base : UINT64_MAX;
        result = offset > volume->size || want > volume->size - offset
                     ? AETHER_INVALID
                 : want == 0
                     ? AETHER_OK
                     : aether_memory_read(volume->memory, offset, bytes, want);
        posix_vfs_release_volume(volume);
        if (result == AETHER_OK)
            *length = want;
        return result;
    }
    void *driver_context;
    const struct posix_filesystem *driver =
        posix_vfs_owner(entry.identifier, &driver_context);
    if (driver == NULL || driver->read == NULL)
        return AETHER_NOT_SUPPORTED;
    if (want == 0)
        return AETHER_OK;
    size_t scratch_size = (want + page - 1) & ~((size_t)page - 1);
    int64_t scratch = aether_memory_create(scratch_size, AETHER_PROT_READ |
                                                             AETHER_PROT_WRITE);
    if (scratch < 0)
        return (int)scratch;
    size_t actual = 0;
    result = driver->read(driver_context, entry.identifier, 0,
                          (aether_handle_t)scratch, 0, want, &actual);
    if (result == AETHER_OK && actual != 0)
        result = aether_memory_read((aether_handle_t)scratch, 0, bytes, actual);
    (void)aether_destroy_handle((aether_handle_t)scratch);
    if (result != AETHER_OK)
        return result;
    *length = actual;
    return AETHER_OK;
}

/* Segment copying finishes after the source files have been opened. */
static void loader_close(void *context, const void *data) {
    (void)context;
    (void)data;
}

static int64_t loader_view(void *context, const void *data, size_t file_size,
                           size_t total, size_t prefix, uint32_t protections) {
    const struct posix_loader *loader = context;
    uintptr_t address = (uintptr_t)data;
    for (size_t index = 0; index < loader->count; ++index) {
        uintptr_t start = loader->files[index].mapping;
        size_t size = loader->files[index].size;
        if (start != 0 && address >= start && address - start <= size &&
            file_size <= size - (address - start))
            return aether_memory_view(loader->files[index].memory,
                                      address - start, file_size, total, prefix,
                                      protections);
    }
    return posix_vfs_image_view(data, file_size, total, prefix, protections);
}

int posix_loader_source(const struct posix_process *process,
                        struct posix_loader *loader,
                        struct aether_image_source *source) {
    if (page == 0)
        return AETHER_NOT_SUPPORTED;
    *loader = (struct posix_loader){.process = process};
    *source = (struct aether_image_source){.open = loader_open,
                                           .close = loader_close,
                                           .context = loader,
                                           .view = loader_view};
    return AETHER_OK;
}
