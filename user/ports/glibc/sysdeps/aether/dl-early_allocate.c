/* Where the initial thread's TLS block comes from.

   `__libc_setup_tls` runs in every program's startup, before `main`, and it
   asks for one block of memory to hold the thread control block and the
   static TLS image. glibc's generic answer is `__sbrk`, and its Linux answer
   is `brk` -- neither of which exists here: the heap on this system is a
   memory object mapped on demand, not an extent that grows, so `brk` is the
   generic stub and `__sbrk` with it. Without this file `_dl_early_allocate`
   returns NULL for every program on the machine and startup ends at
   `_startup_fatal_tls_error`, which is a silent death from the outside.

   The block is never given back and does not have to be: it is the main
   thread's TLS, and it lives as long as the process does. So the mapping is
   made and the handle to it is dropped -- what keeps the memory alive is the
   mapping, the same way `posix/loader.c` lets go of the files it maps.

   `size` arrives already carrying the alignment slack glibc wants;
   `_dl_tls_block_align` picks the aligned pointer out of what comes back, so
   the only thing this has to get right is being big enough.

   Copyright (C) 2002-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2.1 of the License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; if not, see
   <https://www.gnu.org/licenses/>.  */

#include <ldsodefs.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#include <aether/syscall.h>

void *_dl_early_allocate(size_t size) {
    if (size == 0)
        return NULL;
    /* A memory object and a mapping of one are both whole pages, so the
       request is rounded up rather than handed on as it came. */
    size_t page = GLRO(dl_pagesize);
    if (page == 0)
        page = 4096;
    size = (size + page - 1) & ~(page - 1);
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return NULL;
    int64_t mapping = aether_map_any(0, (uint64_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapping < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return NULL;
    }
    (void)aether_destroy_handle((uint64_t)memory);
    return (void *)(uintptr_t)mapping;
}
