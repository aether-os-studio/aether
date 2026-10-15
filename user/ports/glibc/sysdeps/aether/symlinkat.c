/* `symlinkat`, which makes a name that leads to another name.

   The target is not resolved: a symbolic link stores the name it was given,
   and what it leads to is worked out when somebody follows it. So the first
   string is taken as it is, and the second is the path of the link itself,
   which is what the descriptor is for -- a relative one is resolved against
   it. The server refuses an empty target, because a name that is a link to
   nothing could never lead anywhere.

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
#include <unistd.h>

#include <aether/posix.h>

#include "aether-pair.h"

/* Make a link to FROM called TO relative to FD.  */
int symlinkat(const char *from, int fd, const char *to) {
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);
    /* The target is not resolved against anything, so the first handle is
       never looked at. */
    return __aether_finish(
        __aether_pair_request(AETHER_POSIX_SYMLINK, from, AT_FDCWD, to, fd));
}
