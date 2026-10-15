/* `lseek`, which is a position the description keeps.

   The position belongs to the description and not to the descriptor -- two
   descriptors that share one file share the position -- and the server is
   where it lives, so this is a request whose answer is the offset that
   resulted. Not every descriptor has one: a terminal, a pipe and the null
   device have no place to be and no size to be within, and the server answers
   those with `ESPIPE` rather than pretending.

   The generic `io/lseek.c` is a stub, which makes this file load-bearing twice
   over: a program that reads a file in pieces needs it, and so does every
   directory walk, because `rewinddir` and `seekdir` are seeks on the
   descriptor behind a `DIR`.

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

#include <errno.h>
#include <unistd.h>
#include <sys/types.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Seek to OFFSET on FD, starting from WHENCE.  */
off_t __libc_lseek(int fd, off_t offset, int whence) {
    if (fd < 0)
        return __aether_finish(EBADF);
    switch (whence) {
    case SEEK_SET:
    case SEEK_CUR:
    case SEEK_END:
        break;
    default:
        return __aether_finish(EINVAL);
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_SEEK,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)offset,
                      whence == SEEK_SET   ? 0
                      : whence == SEEK_CUR ? 1
                                           : 2}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    return (off_t)control.arguments[0];
}
weak_alias(__libc_lseek, __lseek) weak_alias(__libc_lseek, lseek)
    libc_hidden_def(__lseek);
