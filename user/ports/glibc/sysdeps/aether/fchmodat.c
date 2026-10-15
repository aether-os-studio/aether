/* `fchmodat`, which changes what a file is.

   The mode travels in a request that has no room for a flag about which file
   is meant, so `AT_SYMLINK_NOFOLLOW` cannot be honoured: the server would
   follow the last link and change what it points at, where the caller asked
   about the link itself. Refusing it is the answer that does not set a mode on
   the wrong file, and it is the one Linux gives where the kernel cannot do it
   either.

   The descriptor is still resolved here, and the request carries the handle
   for it. A path the server cannot resolve against that handle is the one gap
   this port has on this call; see the note in `posix/files.c`.

   Copyright (C) 2006-2026 Free Software Foundation, Inc.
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
#include <fcntl.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

int fchmodat(int fd, const char *file, mode_t mode, int flag) {
    if (file == NULL)
        return __aether_finish(EFAULT);
    if ((flag & ~AT_SYMLINK_NOFOLLOW) != 0)
        return __aether_finish(EINVAL);
    if ((flag & AT_SYMLINK_NOFOLLOW) != 0)
        return __aether_finish(ENOTSUP);
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CHMOD,
        .arguments = {(uint64_t)mode & 07777U, __aether_directory(fd)}};
    return __aether_finish(__aether_path_request(&control, file, NULL, NULL));
}
libc_hidden_def(fchmodat)
