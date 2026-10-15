/* `chroot`, which is the server holding a process to the top of a tree.

   Every path a program gives is resolved by the server, and what "the top of
   the filesystem" means is therefore the server's to keep rather than
   something this side can set: the kernel here holds no root for a program,
   and the directory the call names is on the other side of the connection.
   So the request is a path and nothing else, like `chdir`'s, and what it
   changes is the name the server resolves every absolute path against.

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

/* Make PATH the top of the filesystem this process sees.  */
int __chroot(const char *path) {
    if (path == NULL)
        return __aether_finish(EFAULT);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_CHROOT};
    return __aether_finish(__aether_path_request(&control, path, NULL, NULL));
}

weak_alias(__chroot, chroot)
