/* `symlink`, which is `symlinkat` with no directory.

   The generic `io/symlink.c` is a stub -- `ENOSYS` -- and glibc's real one is
   in the Linux directory, which this port keeps off its search path. Without
   this file a program that makes a link is told the call does not exist.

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

#include <fcntl.h>
#include <unistd.h>

/* Make a link to FROM called TO.  */
int __symlink(const char *from, const char *to) {
    return symlinkat(from, AT_FDCWD, to);
}
weak_alias(__symlink, symlink)
