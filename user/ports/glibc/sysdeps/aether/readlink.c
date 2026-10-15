/* `readlink`, which is `readlinkat` with no directory.

   The generic `io/readlink.c` is a stub, and a path that leads somewhere is
   the one thing a program walking a filesystem cannot do without: without this
   file `/bin` is a name that cannot be read, so it cannot be followed either.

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

/* Read the contents of the symbolic link PATH into no more than
   LEN bytes of BUF.  The contents are not null-terminated.
   Returns the number of characters read, or -1 for errors.  */
ssize_t __readlink(const char *path, char *buffer, size_t len) {
    return readlinkat(AT_FDCWD, path, buffer, len);
}
weak_alias(__readlink, readlink)
