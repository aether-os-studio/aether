/* `getdents64`, which is one block of a directory's entries.

   On a Linux system this is a system call and the kernel writes records in the
   layout `struct dirent64` already has. Here the server answers with its own
   record -- a fixed 280 bytes carrying the name, the inode, the mode and the
   position of the next entry -- and `__aether_read_directory` is what converts
   a block of them into the records a program reads. So there is nothing left
   for this file to do but hand over the buffer and answer with what was
   written.

   The buffer is the caller's and the server writes into it, which is why this
   cannot be the `__aether_room_request` shape every other buffer-taking call
   in the port uses: that one lays a buffer *before* the answer, and this one
   brings the answer back in the caller's own.

   `getdirentries64` is here rather than in a file of its own because this is
   the file that displaced it: glibc's generic `dirent/getdents64.c` is that
   stub, and a port file of the same name shadows it. The two are the same read
   with a position reported beside it -- the position *before* the block, since
   it is the base a caller adds an index to.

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
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

ssize_t __getdents64(int descriptor, void *buffer, size_t size) {
    size_t used = 0;
    int error = __aether_read_directory(descriptor, buffer, size, &used);
    if (error != 0)
        return __aether_finish(error);
    return (ssize_t)used;
}
libc_hidden_def(__getdents64) weak_alias(__getdents64, getdents64);

ssize_t getdirentries64(int fd, char *buffer, size_t size, off64_t *basep) {
    off64_t base = __lseek64(fd, (off_t)0, SEEK_CUR);

    ssize_t result = __getdents64(fd, buffer, size);

    if (result != -1)
        *basep = base;

    return result;
}
