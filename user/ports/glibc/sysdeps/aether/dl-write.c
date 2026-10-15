/* Implementation of the _dl_write function.  Generic version.
   Copyright (C) 2020-2026 Free Software Foundation, Inc.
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

/* The port's copy of glibc's `elf/dl-write.c`, and the whole of what it
   changes is that the write is not locked.

   `RTLD_PRIVATE_ERRNO` puts a lock around the loader's writes to keep its
   private errno from being clobbered by another thread holding
   `dl_load_lock`. The lock is reached through `___rtld_mutex_lock`, a pointer
   in `.data.rel.ro` -- and the loader writes its *first* message before it has
   relocated that section, so the pointer still holds its link-time value and
   the call lands in the middle of whatever was linked at that address. The
   report of the failure is then a worse failure than the one being reported.

   `dl-printf.c` beside this file carries the same change for the same reason,
   and is where the rest of the argument is written down. */

#include <errno.h>
#include <ldsodefs.h>
#include <libc-lock.h>
#include <sys/uio.h>

ssize_t _dl_write(int fd, const void *buffer, size_t length) {
    struct iovec iov = {.iov_base = (void *)buffer, .iov_len = length};
    ssize_t ret;

    ret = __writev(fd, &iov, 1);
    if (ret < 0)
        ret = -errno;

    return ret;
}
