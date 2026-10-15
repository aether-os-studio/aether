/* The three rseq data symbols, as the zero words Linux initializes them to.

   Linux keeps this file in `dl-routines` (`sysdeps/unix/sysv/linux/Makefile`),
   which is the list ld.so and libc.so share, and the port puts it in the same
   list for the same reason: `dl-tls-init-tp.c` writes `_rseq_size` on every
   thread's first pass, and that file is compiled into both. The symbols are
   data, not code, so the only thing a port can change about them is what they
   mean.

   `__rseq_size` of zero is the documented answer for "registration failed or
   was disabled", so it is the truthful one here: the Aether ABI has no `rseq`
   call and the port defines no `RSEQ_SIG`, so registration is the branch that
   answers no (see `rseq-internal.h`). A program is meant to test this word
   before it reads anything else in the area, and on this system the test
   always says no.

   `__rseq_offset` is the one with no honest value. On Linux it is the distance
   from the thread pointer to a 32-byte area the loader keeps beside every
   thread's TLS, and it is set even when registration fails so that the failure
   can be read out of the area. This port never allocates that block --
   `dl-extra_tls.h`, the file that would set the offset, is in the directory
   the port does not read -- so the zero below points at the thread descriptor
   rather than at an area. The symbols are still exported, because a program
   built against Linux's headers names them at link time, and zero with
   `__rseq_size` zero is exactly what that program has been told to expect.

   Copyright (C) 2024-2026 Free Software Foundation, Inc.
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

#include <sysdep.h>

#if __WORDSIZE == 64
#define RSEQ_OFFSET_SIZE	8
#else
#define RSEQ_OFFSET_SIZE	4
#endif

/* Some targets define a macro to denote the zero register.  */
#undef zero

/* Define 3 symbols: '__rseq_size' is public const and then '_rseq_size' and
   '__GI___rseq_size' (both aliases of '__rseq_size') are hidden, '_rseq_size'
   is writable for internal use by the dynamic linker which will initialize
   the value the symbols point to before copy relocations take place.  */

	.globl	__rseq_size
	.type	__rseq_size, %object
	.size	__rseq_size, 4
	.hidden __GI___rseq_size
	.globl	__GI___rseq_size
	.type	__GI___rseq_size, %object
	.size	__GI___rseq_size, 4
	.hidden _rseq_size
	.globl	_rseq_size
	.type	_rseq_size, %object
	.size	_rseq_size, 4
	.section .data.rel.ro
	.balign 4
__rseq_size:
__GI___rseq_size:
_rseq_size:
	.zero	4

/* Define 3 symbols: '__rseq_offset' is public const and then '_rseq_offset'
   and '__GI___rseq_offset' (both aliases of '__rseq_offset') are hidden,
   '_rseq_offset' is writable for internal use by the dynamic linker which will
   initialize the value the symbols point to before copy relocations take
   place.  */

	.globl	__rseq_offset
	.type	__rseq_offset, %object
	.size	__rseq_offset, RSEQ_OFFSET_SIZE
	.hidden __GI___rseq_offset
	.globl	__GI___rseq_offset
	.type	__GI___rseq_offset, %object
	.size	__GI___rseq_offset, RSEQ_OFFSET_SIZE
	.hidden _rseq_offset
	.globl	_rseq_offset
	.type	_rseq_offset, %object
	.size	_rseq_offset, RSEQ_OFFSET_SIZE
	.section .data.rel.ro
	.balign RSEQ_OFFSET_SIZE
__rseq_offset:
__GI___rseq_offset:
_rseq_offset:
	.zero	RSEQ_OFFSET_SIZE
