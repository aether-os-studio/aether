/* `truncate`, which is `ftruncate` of a name.

   glibc's own `sysdeps/posix/truncate.c` is what answers this today, and it
   answers it by opening the file and closing it again: an `O_WRONLY` open with
   `O_TRUNC` when the length is zero, and an open followed by an `ftruncate`
   when it is not. That is a descriptor, an access check and a name resolved
   twice for a call that needs none of them -- and it cannot make a file longer
   than it was, which is the half `O_TRUNC` does not do.

   The request names the path and the length, and the server resolves the name,
   asks the write bit of it and sets the inode's length. Nothing is opened, so
   a file the caller could not open for writing but is allowed to write is
   still truncated, which is the same asymmetry the path-shaped `chmod` has.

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

/* Truncate PATH to LENGTH bytes.  */
int __truncate(const char *path, off_t length) {
    if (path == NULL)
        return __aether_finish(EFAULT);
    if (length < 0)
        return __aether_finish(EINVAL);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_TRUNCATE,
                                           .arguments = {(uint64_t)length}};
    return __aether_finish(__aether_path_request(&control, path, NULL, NULL));
}

weak_alias(__truncate, truncate)
