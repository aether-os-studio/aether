/* `linkat`, which is a second name for a file that already has one.

   Both names are whole paths and both are resolved, each against its own
   descriptor, and that is what makes this a different call from a rename: the
   file has to be there and the name must not. The server refuses a directory
   -- the tree above it would have two parents -- and refuses a name in another
   filesystem, because a link is not a copy and the inode it names belongs to
   the filesystem that made it.

   `AT_SYMLINK_FOLLOW` is refused rather than dropped. The server resolves the
   source without following it, which is what `link` asks for, so a link made
   to a link where the caller asked about its target would be an answer to a
   question nobody asked.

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

/* Make a link to FROM relative to FROMFD called TO relative to TOFD.  */
int linkat(int fromfd, const char *from, int tofd, const char *to, int flags) {
    if (flags != 0)
        return __aether_finish(EINVAL);
    if (fromfd != AT_FDCWD &&
        (fromfd < 0 || fromfd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);
    if (tofd != AT_FDCWD && (tofd < 0 || tofd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);
    return __aether_finish(
        __aether_pair_request(AETHER_POSIX_LINK, from, fromfd, to, tofd));
}
