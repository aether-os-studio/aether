/* `fchownat`, which is how every other ownership call is made: one request,
   with the two flags the server has for saying which file is meant.

   `AT_SYMLINK_NOFOLLOW` stops the walk at the last link and is `lchown`;
   `AT_EMPTY_PATH` says the path is not what names the file, the descriptor is,
   and is `fchown`. Both are about the file rather than about what is done to
   it, which is why they are the only two.

   A number of -1 says "leave this one as it is". The server resolves that
   against what the file already has, because what it already has is something
   only that side read.

   Copyright (C) 2005-2026 Free Software Foundation, Inc.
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
#include <sys/types.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Change the owner and group of FILE.  */
int fchownat(int fd, const char *file, uid_t owner, gid_t group, int flag) {
    if (file == NULL)
        return __aether_finish(EFAULT);
    if ((flag & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0)
        return __aether_finish(EINVAL);
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CHOWN,
        .arguments = {(uint64_t)(uint32_t)owner, (uint64_t)(uint32_t)group,
                      __aether_directory(fd), (uint64_t)flag}};
    return __aether_finish(__aether_path_request(&control, file, NULL, NULL));
}
