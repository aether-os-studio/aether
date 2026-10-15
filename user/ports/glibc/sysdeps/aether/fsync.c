/* `fsync`, which is the server making a file's bytes durable.

   The generic `misc/fsync.c` is a stub -- it sets `ENOSYS` and returns --
   and the file glibc uses on Linux is in `sysdeps/unix/sysv/linux`, which
   this port keeps off its search path. So without this file a program that
   writes a file and then asks for it to be safe is told the call does not
   exist, which is the one answer that makes a program believe its data is
   lost. coreutils reaches for it, and so does the boot's own configuration
   reader.

   The request names the descriptor and nothing else: the file behind it is
   the server's to find, and so is what making it durable means for the
   filesystem it is on. What the server refuses is a descriptor with no bytes
   of its own -- a socket, a pipe, a device -- which is `EINVAL`, the same
   answer Linux gives.

   Copyright (C) 2017-2026 Free Software Foundation, Inc.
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

#include <aether/posix.h>

#include "aether-posix.h"

/* Make all changes done to FD actually appear on disk.  */
int fsync(int fd) {
    if (fd < 0)
        return __aether_finish(EBADF);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FSYNC,
        .arguments = {(uint64_t)(uint32_t)fd}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
libc_hidden_def(fsync)
