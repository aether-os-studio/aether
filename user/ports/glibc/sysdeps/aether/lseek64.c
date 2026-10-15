/* `lseek64`, which on this machine is `lseek`.

   `__OFF_T_MATCHES_OFF64_T` holds here, so `off64_t` and `off_t` are the same
   width and the position a descriptor keeps is already the one `lseek64`
   promises. glibc still keeps the two names apart -- a program built against
   the 32-bit interface expects `lseek` to answer a number that fits in 32 bits
   -- and on this machine that difference is in the header, not here: the call
   below is the same request through the same function.

   Copyright (C) 1991-2026 Free Software Foundation, Inc.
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

#include <errno.h>
#include <unistd.h>
#include <sys/types.h>

/* Seek to OFFSET on FD, starting from WHENCE.  */
off64_t __libc_lseek64(int fd, off64_t offset, int whence) {
    return (off64_t)__libc_lseek(fd, (off_t)offset, whence);
}
weak_alias(__libc_lseek64, __lseek64) weak_alias(__libc_lseek64, lseek64)
