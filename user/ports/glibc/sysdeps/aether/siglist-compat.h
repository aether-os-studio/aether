/* The names of the signals, for the versions that had fewer of them.

   `siglist.S` -- which is assembly, and so the one place in the signal code
   the port cannot take from glibc's C -- builds three tables of names, for the
   three sizes the ABI has had: 32 signals, 64, and `_NSIG`. Which of them a
   binary gets is decided by the symbol version it asks for, and this is the
   file that says so. On Aether there is one version and it is the newest, so
   the two compatibility tables build empty as they do on every system that has
   never had an older one.

   `siglist-compat-def.h`, which writes out one table, is generic and is not
   copied: it is the same file here. */

/* Compatibility signal numbers and their names symbols.  Linux version.
   Copyright (C) 1997-2026 Free Software Foundation, Inc.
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

#include <siglist-compat-def.h>
/* To get _NSIG definition.  */
#define _SIGNAL_H
#include <bits/signum-generic.h>

#if SHLIB_COMPAT(libc, GLIBC_2_0, GLIBC_2_1)
DEFINE_COMPAT_SIGLIST(32, GLIBC_2_0)
#endif

#if SHLIB_COMPAT(libc, GLIBC_2_1, GLIBC_2_3_3)
DEFINE_COMPAT_SIGLIST(64, GLIBC_2_1)
#endif

#if SHLIB_COMPAT(libc, GLIBC_2_3_3, GLIBC_2_32)
DEFINE_COMPAT_SIGLIST(_NSIG, GLIBC_2_3_3)
#endif
