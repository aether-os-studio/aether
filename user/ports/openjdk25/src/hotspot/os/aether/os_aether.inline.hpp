// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_OS_AETHER_INLINE_HPP
#define OS_AETHER_OS_AETHER_INLINE_HPP

#include "runtime/os.hpp"

inline bool os::zero_page_read_protected() { return true; }
inline bool os::uses_stack_guard_pages() { return true; }
inline bool os::must_commit_stack_guard_pages() { return false; }
inline void os::map_stack_shadow_pages(address sp) {}

#endif // OS_AETHER_OS_AETHER_INLINE_HPP
