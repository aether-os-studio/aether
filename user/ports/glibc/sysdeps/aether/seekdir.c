/* `seekdir`, which puts a directory stream where `telldir` said it was.

   The position is the server's own -- the number an entry reports for the one
   after it -- and the server is what is asked to move to it, so nothing here
   has to know what the number means. A seek on a directory is a request the
   server accepts, unlike a Linux kernel, which refuses one outright; what
   makes it work is that a directory's entries and its position are kept by the
   same thing.

   The block is dropped for the reason `rewinddir` drops it: entries buffered
   at the old position are not entries at the new one.

   Copyright (C) 1993-2026 Free Software Foundation, Inc.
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
#include <dirent.h>
#include <unistd.h>

#include <dirstream.h>

/* Seek to position POS in DIRP.  */
void seekdir(DIR *dirp, long int pos) {
    if (dirp == NULL)
        return;

    __libc_lock_lock(dirp->lock);
    (void)__lseek(dirp->fd, (off_t)pos, SEEK_SET);
    dirp->size = 0;
    dirp->offset = 0;
    dirp->filepos = (off_t)pos;
    __libc_lock_unlock(dirp->lock);
}
