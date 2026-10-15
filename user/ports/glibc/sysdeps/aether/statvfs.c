/* `statvfs`, which is `statfs` under the other name.

   The two ask the same question of the same filesystem and differ in how they
   number the answer, so this is the request `statfs` makes and a translation
   of what came back. Two fields have no answer here and are zero: `f_fsid`
   names a mount and nothing in this system is mounted, and `f_flag` is how a
   mount was made, of which the same is true. `f_favail` is `f_ffree`, because
   there is no separate count of inodes a program may still make and the one
   total is the honest answer.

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

/* The counts are the filesystem's own and are copied as they are; the
   remaining words are the ones the structure has and the question does not.
   The whole block is assigned at once so the fields left out -- the filesystem
   id, which is a pair of words, and the spare ones -- are zero. */
static void statvfs_fill(const struct statfs *space, struct statvfs *buf) {
    *buf = (struct statvfs){.f_bsize = space->f_bsize,
                            .f_frsize = space->f_frsize,
                            .f_blocks = space->f_blocks,
                            .f_bfree = space->f_bfree,
                            .f_bavail = space->f_bavail,
                            .f_files = space->f_files,
                            .f_ffree = space->f_ffree,
                            .f_favail = space->f_ffree,
                            .f_namemax = space->f_namelen};
}

/* Return information about the filesystem on which FILE resides.  */
int __statvfs(const char *file, struct statvfs *buf) {
    if (buf == NULL)
        return __aether_finish(EFAULT);

    struct statfs space;
    int error = __aether_path_statfs(file, &space, NULL);
    if (error != 0)
        return __aether_finish(error);
    statvfs_fill(&space, buf);
    return 0;
}

weak_alias(__statvfs, statvfs) libc_hidden_weak(statvfs)
