/* `chdir`, which is the server changing the working directory.

   Every path a program gives is resolved against a directory the server
   holds -- it is the server that walks a relative name, and it keeps the
   result as a path rather than as a descriptor. So changing it is a request
   and not a number the library sets: nothing on this side knows where the
   working directory is.

   The request is a path and nothing else. It cannot be relative to a
   descriptor, because there is no descriptor to be relative to, which is why
   the six argument slots are all zero. The name has to be there and has to be
   a directory; the server answers `ENOTDIR` for anything else, and the check
   comes after the walk, so entering what a link points at works.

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
#include <stddef.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Change the current directory to PATH.  */
int __chdir(const char *path) {
    if (path == NULL)
        return __aether_finish(EFAULT);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_CHDIR};
    return __aether_finish(__aether_path_request(&control, path, NULL, NULL));
}

weak_alias(__chdir, chdir)
