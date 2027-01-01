// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_AETHERVIRTUALMEMORY_HPP
#define OS_AETHER_AETHERVIRTUALMEMORY_HPP

#include <stddef.h>
#include <stdint.h>

namespace AetherVirtualMemory {

enum class Access { none, read, read_write, read_execute, read_write_execute };

// Addresses and lengths are page aligned. A non-null address is an exact
// placement request. An existing mapping at that address is left intact.
char *reserve(size_t bytes, char *address = nullptr);

// The reservation stays in place across commit and uncommit. On recommit,
// pages from an uncommitted range are zero-filled again.
int protect(char *address, size_t bytes, Access access);
int commit(char *address, size_t bytes, bool executable);
int uncommit(char *address, size_t bytes);

int discard(char *address, size_t bytes);
int release(char *address, size_t bytes);

} // namespace AetherVirtualMemory

#endif // OS_AETHER_AETHERVIRTUALMEMORY_HPP
