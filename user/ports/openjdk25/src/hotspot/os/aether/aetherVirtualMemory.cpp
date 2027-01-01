// SPDX-License-Identifier: GPL-2.0-only

#include "aetherVirtualMemory.hpp"

extern "C" {
#include <aether/syscall.h>
}

namespace AetherVirtualMemory {

static int64_t map_reserved(char *address, size_t bytes, uint32_t flags) {
    aether_map_options options{};
    options.version = AETHER_MAP_OPTIONS_VERSION;
    options.flags = AETHER_MAP_ANONYMOUS | flags;
    options.hint = reinterpret_cast<uintptr_t>(address);
    options.length = bytes;
    return aether_map(&options);
}

char *reserve(size_t bytes, char *address) {
    int64_t result =
        map_reserved(address, bytes, address ? AETHER_MAP_FIXED : 0);
    return result < 0
               ? nullptr
               : reinterpret_cast<char *>(static_cast<uintptr_t>(result));
}

int protect(char *address, size_t bytes, Access access) {
    uint32_t flags;
    switch (access) {
    case Access::none:
        flags = 0;
        break;
    case Access::read:
        flags = AETHER_PROT_READ;
        break;
    case Access::read_write:
        flags = AETHER_PROT_READ | AETHER_PROT_WRITE;
        break;
    case Access::read_execute:
        flags = AETHER_PROT_READ | AETHER_PROT_EXECUTE;
        break;
    case Access::read_write_execute:
        flags = AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE;
        break;
    default:
        return AETHER_INVALID;
    }
    return aether_protect(AETHER_CURRENT_SPACE,
                          reinterpret_cast<uintptr_t>(address), bytes, flags);
}

int commit(char *address, size_t bytes, bool executable) {
    return protect(address, bytes,
                   executable ? Access::read_write_execute
                              : Access::read_write);
}

int uncommit(char *address, size_t bytes) {
    // Replace permissions and backing together. The range is never available
    // to another reservation, and allocation failure leaves the old map intact.
    int64_t result =
        map_reserved(address, bytes, AETHER_MAP_FIXED | AETHER_MAP_REPLACE);
    return result < 0 ? static_cast<int>(result) : AETHER_OK;
}

int discard(char *address, size_t bytes) {
    return aether_discard(AETHER_CURRENT_SPACE,
                          reinterpret_cast<uintptr_t>(address), bytes);
}

int release(char *address, size_t bytes) {
    return aether_unmap(AETHER_CURRENT_SPACE,
                        reinterpret_cast<uintptr_t>(address), bytes);
}

} // namespace AetherVirtualMemory
