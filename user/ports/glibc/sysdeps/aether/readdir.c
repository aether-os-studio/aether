/* `readdir`: one entry out of the block, and a new block when it is spent.

   The shape is `sysdeps/unix/sysv/linux/readdir.c` -- a refill loop over the
   buffer inside the `DIR`, and a lock around it -- because the buffer is what
   makes a `readdir` cheap: the server answers a whole block per request and
   the entries are handed out of it one at a time without asking anything.
   What differs is only the refill, which is `getdents64.c` here.

   The end of the directory is a block of zero bytes and is not an error, so
   `errno` is left as the caller found it; a failure is kept in the stream as
   well, because `readdir_r` has to report it as a return value rather than
   through `errno`.

   The stub this replaces sets `errno` and returns, which is why the file has
   to exist: a library whose every directory read fails is one nothing can walk
   a filesystem with.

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

#include <dirstream.h>

#include "aether-posix.h"

/* Read a directory entry from DIRP.  */
struct dirent *__readdir_unlocked(DIR *dirp) {
    struct dirent *entry;
    int saved_errno = errno;

    if (dirp->offset >= dirp->size) {
        /* We've emptied out our buffer.  Refill it.  */
        size_t maxread = dirp->allocation;
        size_t used = 0;

        int error =
            __aether_read_directory(dirp->fd, dirp->data, maxread, &used);
        if (error != 0) {
            dirp->errcode = error;
            __set_errno(error);
            return NULL;
        }
        if (used == 0) {
            /* The server answers an empty block for the end of a directory;
               POSIX treats that as a regular end-of-directory condition, so
               errno is put back to say success rather than failure.  */
            __set_errno(saved_errno);
            return NULL;
        }
        dirp->size = used;

        /* Reset the offset into the buffer.  */
        dirp->offset = 0;
    }

    entry = (struct dirent *)&dirp->data[dirp->offset];
    dirp->offset += entry->d_reclen;
    dirp->filepos = entry->d_off;

    return entry;
}

struct dirent *__readdir(DIR *dirp) {
    struct dirent *entry;

#if IS_IN(libc)
    __libc_lock_lock(dirp->lock);
#endif
    entry = __readdir_unlocked(dirp);
#if IS_IN(libc)
    __libc_lock_unlock(dirp->lock);
#endif

    return entry;
}
weak_alias(__readdir, readdir)
