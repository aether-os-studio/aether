/* `fchmod`, which changes the mode of the file a descriptor holds.

   This is the one of the three mode calls where the descriptor and the mode
   are the first two arguments in that order and there is no path at all: the
   file is named by the number rather than by a name, and the request says so
   by carrying the two words and no region.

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
#include <sys/stat.h>
#include <sys/types.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Change the permissions of the file referenced by FD to MODE.  */
int __fchmod(int fd, mode_t mode) {
    if (fd < 0)
        return __aether_finish(EBADF);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FCHMOD,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)mode & 07777U}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}
weak_alias(__fchmod, fchmod)
