/* `renameat`, which gives an entry the name it is to have instead of the one
   it has.

   Both names are paths and both are resolved, each against its own descriptor.
   The second may name nothing at all, which is what a rename usually does --
   and where it does name something, replacing it is the whole of what makes
   this call worth having, because it is one operation to the filesystem where
   an unlink and a link are two.

   Copyright (C) 2005-2026 Free Software Foundation, Inc.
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
#include <fcntl.h>
#include <stdio.h>

#include <aether/posix.h>

#include "aether-pair.h"

/* Rename the file OLD relative to OLDFD to NEW relative to NEWFD.  */
int __renameat(int oldfd, const char *old, int newfd, const char *new) {
    if (oldfd != AT_FDCWD && (oldfd < 0 || oldfd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);
    if (newfd != AT_FDCWD && (newfd < 0 || newfd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);
    return __aether_finish(
        __aether_pair_request(AETHER_POSIX_RENAME, old, oldfd, new, newfd));
}
libc_hidden_def(__renameat) weak_alias(__renameat, renameat);
