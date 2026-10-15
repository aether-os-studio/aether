/* Whether `timer_t` used to be an `int` and a binary may still assume it is.

   On x86_64 it never was, so the answer is no and the compatibility list of
   old timer identifiers in `kernel-posix-timers.h` stays empty. The file is
   here because that header includes it by name and the port has no
   `unix/sysv/linux` beneath it. */

/* timer_t/int compatibility transition.  Generic version.
   Copyright (C) 2021-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public License as
   published by the Free Software Foundation; either version 2.1 of the
   License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; see the file COPYING.LIB.  If
   not, see <https://www.gnu.org/licenses/>.  */

/* timer_t did not change size (from int to a pointer type).  */
#define TIMER_T_WAS_INT_COMPAT 0
