/* The thread's own state that is not a thread's business to declare.

   Linux's, whole. The one thing it does is say where the state lives: inside
   the thread control block, at `struct pthread`'s `tls_state` member
   (`nptl/descr.h`). That member is the thread library's and is there whether
   or not this file is Linux's, so a port that kept the generic file -- which
   puts the same state in a `__thread` variable of its own -- would have two
   of them.

   The rest of the file is why this one is load-bearing rather than incidental:
   it includes `<pthreadP.h>`, and `string/strerror_l.c` reaches it for
   `errno` and `__set_errno`, which arrive through that include on every system
   where this file is Linux's. */

/* Per-thread state.  Linux version.
   Copyright (C) 2020-2026 Free Software Foundation, Inc.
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

#ifndef _TLS_INTERNAL_H
#define _TLS_INTERNAL_H 1

#include <stdlib.h>
#include <pthreadP.h>

static inline struct tls_internal_t *__glibc_tls_internal(void) {
    return &THREAD_SELF->tls_state;
}

extern void __glibc_tls_internal_free(void) attribute_hidden;

#endif
