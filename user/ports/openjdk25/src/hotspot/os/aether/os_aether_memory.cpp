// SPDX-License-Identifier: GPL-2.0-only

#include "aetherVirtualMemory.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/globals.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/debug.hpp"

using AetherVirtualMemory::Access;

void os::large_page_init() {
    if (UseLargePages) {
        warning("Aether currently provides base page mappings");
        UseLargePages = false;
    }
}

size_t os::large_page_size() { return 0; }
bool os::can_commit_large_page_memory() { return false; }

char *os::pd_reserve_memory_special(size_t bytes, size_t alignment,
                                    size_t page_size, char *address,
                                    bool executable) {
    return nullptr;
}

bool os::pd_release_memory_special(char *address, size_t bytes) {
    return pd_release_memory(address, bytes);
}

char *os::pd_reserve_memory(size_t bytes, bool executable) {
    return AetherVirtualMemory::reserve(bytes);
}

char *os::pd_attempt_reserve_memory_at(char *address, size_t bytes,
                                       bool executable) {
    return AetherVirtualMemory::reserve(bytes, address);
}

bool os::pd_commit_memory(char *address, size_t bytes, bool executable) {
    return AetherVirtualMemory::commit(address, bytes, executable) == 0;
}

bool os::pd_commit_memory(char *address, size_t bytes, size_t alignment_hint,
                          bool executable) {
    return pd_commit_memory(address, bytes, executable);
}

void os::pd_commit_memory_or_exit(char *address, size_t bytes, bool executable,
                                  const char *message) {
    int status = AetherVirtualMemory::commit(address, bytes, executable);
    if (status != 0) {
        vm_exit_out_of_memory(bytes, OOM_MMAP_ERROR, "%s (Aether status %d)",
                              message, status);
    }
}

void os::pd_commit_memory_or_exit(char *address, size_t bytes,
                                  size_t alignment_hint, bool executable,
                                  const char *message) {
    pd_commit_memory_or_exit(address, bytes, executable, message);
}

bool os::pd_uncommit_memory(char *address, size_t bytes, bool executable) {
    return AetherVirtualMemory::uncommit(address, bytes) == 0;
}

bool os::pd_release_memory(char *address, size_t bytes) {
    return AetherVirtualMemory::release(address, bytes) == 0;
}

bool os::pd_unmap_memory(char *address, size_t bytes) {
    return pd_release_memory(address, bytes);
}

char *os::pd_map_memory(int index, const char *name, size_t offset, char *base,
                        size_t bytes, bool read_only, bool executable) {
    return static_cast<char *>(aether_c_map_file(
        index, offset, base, bytes, !read_only, executable, false, false));
}

char *os::map_memory_to_file(char *base, size_t bytes, int index) {
    if (aether_c_resize(index, bytes) != 0)
        return nullptr;
    return static_cast<char *>(aether_c_map_file(index, 0, base, bytes, true,
                                                 false, true, base != nullptr));
}

char *os::pd_attempt_map_memory_to_file_at(char *base, size_t bytes,
                                           int index) {
    if (aether_c_resize(index, bytes) != 0)
        return nullptr;
    return static_cast<char *>(
        aether_c_map_file(index, 0, base, bytes, true, false, true, false));
}

char *os::map_memory_to_file_aligned(size_t bytes, size_t alignment, int index,
                                     MemTag tag) {
    char *base = reserve_memory_aligned(bytes, alignment, tag, false);
    if (base == nullptr)
        return nullptr;
    if (map_memory_to_file(base, bytes, index) == nullptr) {
        release_memory(base, bytes);
        return nullptr;
    }
    MemTracker::record_virtual_memory_commit(reinterpret_cast<address>(base),
                                             bytes, CALLER_PC);
    return base;
}

bool os::pd_create_stack_guard_pages(char *base, size_t bytes) {
    return guard_memory(base, bytes);
}

bool os::supports_map_sync() { return false; }

bool os::has_allocatable_memory_limit(size_t *) { return false; }

bool os::numa_has_group_homing() { return false; }
size_t os::numa_get_groups_num() { return 1; }
int os::numa_get_group_id() { return 0; }
int os::numa_get_group_id_for_address(const void *) { return 0; }
bool os::numa_get_group_ids_for_range(const void **, int *groups,
                                      size_t count) {
    for (size_t i = 0; i < count; ++i)
        groups[i] = 0;
    return true;
}
size_t os::numa_get_leaf_groups(uint *groups, size_t count) {
    if (count != 0)
        *groups = 0;
    return count != 0;
}
void os::numa_make_local(char *, size_t, int) {}
void os::numa_make_global(char *, size_t) {}

bool os::committed_in_range(address base, size_t bytes, address &start,
                            size_t &size) {
    const size_t page = vm_page_size();
    start = nullptr;
    size = 0;
    for (size_t offset = 0; offset < bytes; offset += page) {
        if (is_readable_pointer(base + offset)) {
            if (start == nullptr)
                start = base + offset;
            size += page;
        } else if (start != nullptr) {
            break;
        }
    }
    return start != nullptr;
}

int os::create_file_for_heap(const char *) {
    // File-backed heap allocation requires an anonymous filesystem object.
    return aether_c_error(AETHER_NOT_SUPPORTED);
}

void os::print_memory_mappings(char *, size_t, outputStream *stream) {
    stream->print_cr("Aether does not expose a virtual memory mapping list");
}

void os::pd_realign_memory(char *address, size_t bytes, size_t alignment_hint) {
    // Committed mappings use the kernel's base page size.
}

void os::pd_disclaim_memory(char *address, size_t bytes) {
    AetherVirtualMemory::discard(address, bytes);
}

size_t os::pd_pretouch_memory(void *first, void *last, size_t page_size) {
    return page_size;
}

bool os::protect_memory(char *address, size_t bytes, ProtType protection,
                        bool is_committed) {
    if (bytes > SIZE_MAX - (vm_page_size() - 1)) {
        return false;
    }
    Access access;
    switch (protection) {
    case MEM_PROT_NONE:
        access = Access::none;
        break;
    case MEM_PROT_READ:
        access = Access::read;
        break;
    case MEM_PROT_RW:
        access = Access::read_write;
        break;
    case MEM_PROT_RWX:
        access = Access::read_write_execute;
        break;
    default:
        return false;
    }
    return AetherVirtualMemory::protect(address, align_up_vm_page_size(bytes),
                                        access) == 0;
}

bool os::guard_memory(char *address, size_t bytes) {
    return protect_memory(address, bytes, MEM_PROT_NONE);
}

bool os::unguard_memory(char *address, size_t bytes) {
    return protect_memory(address, bytes, MEM_PROT_RW);
}

char *os::reserve_memory_aligned(size_t bytes, size_t alignment, MemTag tag,
                                 bool executable) {
    const size_t granularity = vm_allocation_granularity();
    assert(alignment >= granularity && is_power_of_2(alignment),
           "invalid alignment");
    assert(is_aligned(bytes, granularity), "unaligned reservation size");
    const size_t slack = alignment - granularity;
    if (bytes > SIZE_MAX - slack) {
        return nullptr;
    }
    const size_t total = bytes + slack;
    char *base = reserve_memory(total, tag, executable);
    if (base == nullptr) {
        return nullptr;
    }
    char *aligned = align_up(base, alignment);
    const size_t prefix = aligned - base;
    const size_t suffix = slack - prefix;
    if (prefix != 0 && !release_memory(base, prefix)) {
        guarantee(release_memory(base, total), "releasing reservation failed");
        return nullptr;
    }
    if (suffix != 0 && !release_memory(aligned + bytes, suffix)) {
        guarantee(release_memory(aligned, bytes + suffix),
                  "releasing reservation failed");
        return nullptr;
    }
    return aligned;
}
