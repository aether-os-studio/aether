/* `ftruncate`, which is the server setting the length of a file.

   The generic `misc/ftruncate.c` is a stub -- `ENOSYS` and return -- and the
   file glibc uses on Linux is in `sysdeps/unix/sysv/linux`, which this port
   keeps off its search path. A program that writes a file and then asks for it
   to be a different length is told the call does not exist.

   The request names the descriptor and the length: the file behind it is the
   server's, and the descriptor's own copy of the inode is the one shortened,
   which is what makes the call work on a file the program never named. A
   negative length is refused here rather than sent, because `EINVAL` is what
   Unix answers and the wire has no sign for the server to read it from.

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
#include <sys/types.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Truncate the file referenced by FD to LENGTH bytes.  */
int __ftruncate(int fd, off_t length) {
    if (fd < 0)
        return __aether_finish(EBADF);
    if (length < 0)
        return __aether_finish(EINVAL);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FTRUNCATE,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)length}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}

weak_alias(__ftruncate, ftruncate)
