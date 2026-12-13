/* `dup3`, which is `dup2` that says what the new descriptor should be.

   Two differences and both are checks rather than copies. `O_CLOEXEC` is the
   whole of the flags word, and it is a bit the server sets on the copy as it
   makes it, so the two are one request rather than a copy and a `fcntl`. The
   other is that naming the same descriptor twice is refused: `dup2` answers
   the number it was given, and `dup3` -- which exists for programs that want
   the copy to be close-on-exec and cannot have that be two steps -- is defined
   to answer `EINVAL`, because a caller that passed the same number twice has
   made a mistake and a quiet success would hide it.

   This is also what `dup2` is written on top of elsewhere, but not here:
   glibc's `sysdeps/posix/dup2.c` beats `io/dup2.c` on this port's search path
   and does the copy with `F_DUPFD`, which reaches the library's own
   descriptors as well. A descriptor of the library's is copied by the library,
   since the server has never heard of the number.

   Copyright (C) 2008-2026 Free Software Foundation, Inc.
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
#include <unistd.h>

#include <aether/posix.h>

#include "aether-cdev.h"
#include "aether-card.h"
#include "aether-posix.h"
#include "event-local.h"

/* Duplicate FD to FD2, closing the old FD2 and making FD2 be
   open the same file as FD is which setting flags according to
   FLAGS.  Return FD2 or -1.  */
int __dup3(int fd, int fd2, int flags) {
    if (fd < 0 || fd2 < 0)
        return __aether_finish(EBADF);
    if (fd == fd2)
        return __aether_finish(EINVAL);
    if ((flags & ~O_CLOEXEC) != 0)
        return __aether_finish(EINVAL);

    /* A copy of one of the library's own descriptors stays in the library's
       range, which is the only place its numbers are. A target below it is
       refused rather than quietly answered at some other number, since the
       caller named where the copy has to be. */
    int copy = 0;
    int local = __aether_local_dup_to(fd, fd2, &copy);
    if (local < 0)
        return __aether_finish(EBADF);
    if (local > 0) {
        int value = (flags & O_CLOEXEC) != 0 ? 1 : 0;
        (void)__aether_local_cloexec(copy, 1, &value);
        return copy;
    }

    if (fd >= (int)AETHER_POSIX_FD_LIMIT || fd2 >= (int)AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EBADF);
    __aether_eventfd_forget(fd2);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_DUP,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)(uint32_t)fd2, 1,
                      (flags & O_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    /* The old occupant of that number is closed by the copy, and anything
       watching the number was watching that occupant. */
    if (error == 0)
        __aether_epoll_forget(fd2);
    /* A copy of a card is a second name for one connection, and the library
       has to be told which: a program that hands the copy to its event loop --
       which is what registering a descriptor with one does -- would otherwise
       wait on a number the card table has never heard of. */
    if (error == 0)
        __aether_card_dup(fd, fd2);
    if (error == 0)
        __aether_cdev_dup(fd, fd2);
    return error == 0 ? fd2 : __aether_finish(error);
}

libc_hidden_def(__dup3) weak_alias(__dup3, dup3)
