/* `telldir`, which is a field read.

   The position is kept in the stream as it is read -- the word after each
   record -- so answering it costs nothing and asks the server nothing. What
   the number means is the server's business; a program may hand it back to
   `seekdir` and nothing else.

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

#include <dirent.h>

#include <dirstream.h>

/* Return the current position of DIRP.  */
long int telldir(DIR *dirp) {
    long int position;

    __libc_lock_lock(dirp->lock);
    position = (long int)dirp->filepos;
    __libc_lock_unlock(dirp->lock);

    return position;
}
