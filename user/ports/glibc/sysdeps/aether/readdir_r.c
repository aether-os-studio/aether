/* `readdir_r`, which is `readdir` into the caller's own buffer.

   Taken from `sysdeps/unix/sysv/linux/readdir_r.c`, and the two things worth
   knowing about it are upstream's. The lock is held across the loop, so the
   refill and the copy cannot be separated by another thread advancing the same
   stream. And a name too long for the caller's structure is skipped with
   `ENAMETOOLONG` recorded rather than returned, because the record is wider
   than the entry the caller asked for and there is nowhere to put it.

   The error travels two ways on purpose: in `errno` while the loop runs, which
   is how a failure from the refill reaches the code below, and in the return
   value, which is what POSIX says this call reports. `readdir64_r` is this
   same function -- see `readdir64_r.c`.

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

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

#include <dirstream.h>

/* Read a directory entry from DIRP.  */
int __readdir_r(DIR *dirp, struct dirent *entry, struct dirent **result) {
    struct dirent *dp = NULL;
    size_t reclen = 0;
    int saved_errno = errno;

    __libc_lock_lock(dirp->lock);

    while (1) {
        /* If errno is changed from 0, the NULL return value indicates
           an actual error.  It overrides a pending ENAMETOOLONG error.  */
        __set_errno(0);
        dp = __readdir_unlocked(dirp);
        if (dp == NULL) {
            if (errno != 0)
                dirp->errcode = errno;
            break;
        }

        reclen = dp->d_reclen;
        if (reclen <= offsetof(struct dirent, d_name) + NAME_MAX + 1)
            break;

        /* The record is very long.  It could still fit into the
           caller-supplied buffer if we can skip padding at the end.  */
        size_t namelen = _D_EXACT_NAMLEN(dp);
        if (namelen <= NAME_MAX) {
            reclen = offsetof(struct dirent, d_name) + namelen + 1;
            break;
        }

        /* The name is too long.  Ignore this file.  */
        dirp->errcode = ENAMETOOLONG;
    }

    if (dp != NULL) {
        *result = memcpy(entry, dp, reclen);
        entry->d_reclen = reclen;
    } else
        *result = NULL;

    __libc_lock_unlock(dirp->lock);

    __set_errno(saved_errno);
    return dp != NULL ? 0 : dirp->errcode;
}
weak_alias(__readdir_r, readdir_r)
