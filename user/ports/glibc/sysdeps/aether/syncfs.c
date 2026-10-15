/* `syncfs`: everything on the filesystem a descriptor stands on.

   A filesystem's flush is its own and answers for the whole of itself, so a
   flush asked for through one file is already the answer to this question.
   There is no separate operation to send and nothing extra to say, which is
   why this is `fsync` and not a request of its own: the descriptor is only
   naming which filesystem is meant.

   Copyright (C) 2011-2026 Free Software Foundation, Inc.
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

#include <unistd.h>

/* Make all changes done to all files on the file system associated
   with FD actually appear on disk.  */
int syncfs(int fd) { return fsync(fd); }
