// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "osSupport.hpp"

extern "C" {
#include <aether/boot.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <aether/umalloc.h>
}

namespace {

struct ImageFile {
    aether_handle_t contents;
    uint64_t size;
};

ImageFile *from_handle(ImageFileHandle handle) {
    return handle == -1
               ? nullptr
               : reinterpret_cast<ImageFile *>(static_cast<uintptr_t>(handle));
}

size_t page_extent(size_t bytes) {
    return bytes > SIZE_MAX - (AETHER_PAGE_SIZE - 1)
               ? 0
               : (bytes + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
}

} // namespace

ImageFileHandle osSupport::openReadOnly(const char *path) {
    const aether_bootstrap *boot = aether_entry_bootstrap();
    if (boot == nullptr || path == nullptr || path[0] == '\0')
        return -1;
    device_session root;
    if (tree_connect(&root, boot->endpoint, "fs/root", 0) != AETHER_OK)
        return -1;

    tree_info info;
    int64_t handle = tree_lookup(&root, path, true, &info);
    if (handle == AETHER_OK) {
        handle = (info.mode & TREE_KIND) == TREE_REGULAR
                     ? tree_snapshot(&root, info.id, &info)
                     : AETHER_WRONG_TYPE;
    }
    device_disconnect(&root);
    if (handle < 0)
        return -1;
    auto *file = static_cast<ImageFile *>(umalloc(sizeof(ImageFile)));
    if (file == nullptr) {
        aether_destroy_handle(static_cast<aether_handle_t>(handle));
        return -1;
    }
    file->contents = static_cast<aether_handle_t>(handle);
    file->size = info.size;
    return reinterpret_cast<intptr_t>(file);
}

jint osSupport::close(ImageFileHandle handle) {
    ImageFile *file = from_handle(handle);
    if (file == nullptr)
        return AETHER_BAD_HANDLE;
    const int status = aether_destroy_handle(file->contents);
    ufree(file);
    return status;
}

jlong osSupport::size(const char *path, ImageFileHandle handle) {
    const ImageFile *file = from_handle(handle);
    return file != nullptr && file->size <= INT64_MAX
               ? static_cast<jlong>(file->size)
               : -1;
}

jlong osSupport::read(ImageFileHandle handle, char *buffer, jlong bytes,
                      jlong offset) {
    const ImageFile *file = from_handle(handle);
    if (file == nullptr || bytes < 0 || offset < 0)
        return -1;
    const auto at = static_cast<uint64_t>(offset);
    if (at >= file->size || bytes == 0)
        return 0;
    const auto wanted = static_cast<uint64_t>(bytes);
    const size_t length = file->size - at < wanted ? file->size - at : wanted;
    return aether_memory_read(file->contents, at, buffer, length) == AETHER_OK
               ? static_cast<jlong>(length)
               : -1;
}

void *osSupport::map_memory(ImageFileHandle handle, const char *path,
                            size_t offset, size_t bytes) {
    const ImageFile *file = from_handle(handle);
    const size_t extent = page_extent(bytes);
    if (file == nullptr || offset > file->size || bytes > file->size - offset ||
        extent == 0)
        return nullptr;
    const int64_t address = aether_map_any(AETHER_CURRENT_SPACE, file->contents,
                                           offset, extent, AETHER_PROT_READ);
    return address < 0
               ? nullptr
               : reinterpret_cast<void *>(static_cast<uintptr_t>(address));
}

int osSupport::unmap_memory(void *address, size_t bytes) {
    const size_t extent = page_extent(bytes);
    return extent == 0
               ? AETHER_INVALID
               : aether_unmap(AETHER_CURRENT_SPACE,
                              reinterpret_cast<uintptr_t>(address), extent);
}

SimpleCriticalSection::SimpleCriticalSection() { ulock_init(&mutex); }
void SimpleCriticalSection::enter() { ulock_lock(&mutex); }
void SimpleCriticalSection::exit() { ulock_unlock(&mutex); }
