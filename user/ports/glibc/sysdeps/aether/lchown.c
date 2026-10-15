/* `lchown`, which is `fchownat` with the flag that stops at the last link.

   What it changes is the ownership of the link itself, which is a real thing
   to change even though the mode of a link is not: following the link would
   change a file the caller did not name.

   Copyright (C) 1996-2026 Free Software Foundation, Inc.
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
#include <sys/types.h>
#include <unistd.h>

/* Change the owner and group of FILE.  */
int __lchown(const char *file, uid_t owner, gid_t group) {
    return fchownat(AT_FDCWD, file, owner, group, AT_SYMLINK_NOFOLLOW);
}
weak_alias(__lchown, lchown)
