/* `close`, which is one request and no local bookkeeping.

   There is nothing here to free and nothing to flush: the descriptor is the
   server's number in the server's table, and closing it is the server giving
   that number up. A descriptor this process never opened is refused by the
   server with the same answer the generic file gives it, so the range check
   below is only about not sending a number that cannot be one.

   The generic `io/close.c` is a stub that sets `errno` and returns, which is
   why this file has to exist: `closedir`, `__open_nocancel`'s failures and
   every teardown in the library go through `__close`.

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
#include <unistd.h>

#include <aether/posix.h>

#include "aether-cdev.h"
#include "aether-card.h"
#include "aether-posix.h"
#include "event-local.h"

/* Close the file descriptor FD.  */
int __close(int fd) {
    if (fd < 0)
        return __aether_finish(EBADF);

    /* A number the library issued, whose object is the library's rather than
       the server's. Closing it gives the number up and, when it was the last
       number naming the object, the object too -- see `event-local.c`. A
       number that is not one of these is the server's, and the request below
       is what closes it. */
    if (__aether_local_close(fd))
        return 0;
    __aether_eventfd_forget(fd);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_CLOSE,
        .arguments = {(uint64_t)(uint32_t)fd}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    /* The number is the server's and is gone once the server says so; what is
       the library's to do is stop watching it, so that the next object to be
       given the number is not found in a set it never met. A close that failed
       left the descriptor open and its watch where it was.

       A card is the server's descriptor and the library's connection, so this
       is also where the connection is told. A copy of the descriptor keeps it,
       which is the count inside the library's table. */
    if (error == 0) {
        __aether_card_close(fd);
        __aether_cdev_close(fd);
        __aether_epoll_forget(fd);
    }
    return __aether_finish(error);
}
libc_hidden_def(__close) weak_alias(__close, close);
