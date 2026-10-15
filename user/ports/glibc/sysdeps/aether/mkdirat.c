/* `mkdirat`, which makes a directory.

   Making a name is a change to the directory that holds it rather than to the
   thing being named -- which does not exist yet and has no mode to be asked
   about -- so it is the directory's write bit that decides, and the server
   asks before it makes the name rather than after. The descriptor is checked
   here as a directory first: that is a question about the caller, and it is
   cheaper than a request.

   The mode is cut to the twelve permission bits before it is sent. The server
   refuses anything above them and POSIX says the rest of a mode is not the
   directory's: a caller that passed the type bits along with the permissions
   asked for the permissions.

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
#include <fcntl.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Create a directory named PATH relative to FD with protections MODE.  */
int mkdirat(int fd, const char *path, mode_t mode) {
    if (path == NULL)
        return __aether_finish(EFAULT);
    if (fd != AT_FDCWD && path[0] != '/') {
        struct stat64 status;
        if (__fstat64(fd, &status) != 0)
            return -1;
        if (!S_ISDIR(status.st_mode))
            return __aether_finish(ENOTDIR);
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MKDIR,
        .arguments = {(uint64_t)mode & 07777U, __aether_directory(fd)}};
    return __aether_finish(__aether_path_request(&control, path, NULL, NULL));
}
