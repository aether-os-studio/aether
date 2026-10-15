/* `fstatvfs`, which is `statvfs` asked with a descriptor.

   The filesystem question is asked of a name -- that is the shape of the
   request -- so the descriptor is turned back into the path it was opened by
   and the same translation is applied to the same answer. What is left here
   is which of the two the caller has.

   Copyright (C) 1998-2026 Free Software Foundation, Inc.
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
#include <stddef.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Return information about the filesystem on which FD resides.  */
int __fstatvfs(int fd, struct statvfs *buf) {
    if (buf == NULL)
        return __aether_finish(EFAULT);

    struct statfs space;
    int error = __aether_fd_statfs(fd, &space, NULL);
    if (error != 0)
        return __aether_finish(error);

    /* As in `statvfs.c`: the counts are copied and the rest is left zero. */
    *buf = (struct statvfs){.f_bsize = space.f_bsize,
                            .f_frsize = space.f_frsize,
                            .f_blocks = space.f_blocks,
                            .f_bfree = space.f_bfree,
                            .f_bavail = space.f_bavail,
                            .f_files = space.f_files,
                            .f_ffree = space.f_ffree,
                            .f_favail = space.f_ffree,
                            .f_namemax = space.f_namelen};
    return 0;
}

weak_alias(__fstatvfs, fstatvfs) libc_hidden_weak(fstatvfs)
