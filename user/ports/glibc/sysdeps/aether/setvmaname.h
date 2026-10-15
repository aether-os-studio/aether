/* Naming memory mappings.

   Aether does not name them. There is no request for it and no `/proc` file
   to read a name back from, so the two functions below are the generic
   ones -- the setter does nothing and the question answers no, which is what
   makes glibc leave the naming out of its own paths rather than call a setter
   that would be ignored.

   `ANON_VMA_NAME_MAX_LEN` is the part that has to be here, because glibc
   sizes a buffer with it and asserts the buffer fits: the name it builds for
   a thread's stack is `" glibc: pthread stack: "` and a thread id, which is
   longer than the 16 the generic file allows, so a build with the generic
   value stops on the assertion in `nptl/allocatestack.c`. The number is
   Linux's -- it is the bound glibc's own names were written against, and with
   nothing here enforcing a bound, the only thing it has to be is large
   enough for them. */

/* Utilities functions to name memory mappings.
   Copyright (C) 2023-2026 Free Software Foundation, Inc.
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

#ifndef __SETVMANAME_H
#define __SETVMANAME_H

#include <stdbool.h>

/* Maximum supported name from initial kernel support, not exported
   by user API.  */
#define ANON_VMA_NAME_MAX_LEN 80

static inline bool __is_decorate_maps_enabled(void) { return false; }

static inline void __set_vma_name(void *start, size_t len, const char *name) {
    (void)start;
    (void)len;
    (void)name;
}

#endif
