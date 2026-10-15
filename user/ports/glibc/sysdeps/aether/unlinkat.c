/* `unlinkat`, which is the one removal there is: `unlink` and `rmdir` are this
   call with and without the flag that says the name is a directory's.

   One request covers both kinds of name, so the flag is the whole of the
   difference between emptying a directory and removing a file. What it does
   not do for a directory is remove one that still has entries -- that is the
   filesystem's refusal, and it arrives as `ENOTEMPTY`.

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

#include "aether-posix.h"

/* Remove the link named NAME.  */
int unlinkat(int fd, const char *name, int flag) {
    if (name == NULL)
        return __aether_finish(EFAULT);
    if ((flag & ~AT_REMOVEDIR) != 0)
        return __aether_finish(EINVAL);
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UNLINK,
        /* The first argument is the kind of name and the second is the
           directory it is resolved against, in that order. */
        .arguments = {flag == AT_REMOVEDIR ? 1 : 0, __aether_directory(fd)}};
    return __aether_finish(__aether_path_request(&control, name, NULL, NULL));
}
