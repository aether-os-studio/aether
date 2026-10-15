/* `inotify`: watching a name for what happens to it.

   This is the one of the four the server keeps, and it is kept there for a
   reason the other three share nothing of: an event is something *another*
   program did to a file, and only the filesystem knows when it happened. So
   there is nothing to emulate here and nothing to hold -- what an instance
   really is, is a pipe the server writes records into, and the descriptor a
   program is handed is the reading end of it. The three calls below are the
   three requests that make and shape one, and a read of the descriptor is an
   ordinary read of a pipe, which is why this file has no read in it.

   The interesting part is the mask. A caller writes one word carrying both
   what it wants to hear about and what it wants done about the watch itself,
   and the two banks are Linux's numbers rather than this system's own. That is
   not a copy that can be left to drift -- a bit that disagreed would not stop
   a build, it would make a watch about the wrong thing -- so each one is held
   against the protocol header at compile time below, from the macro
   `event-local.h` defines.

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
#include <stddef.h>
#include <stdint.h>
#include <sys/inotify.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "event-local.h"

/* Every bit of the mask a program writes, against the server's own copy of it.
   The two banks are read by different code and neither includes the other's
   header, so this is the only place the two are in one scope -- and a `static
   assert` that fails here fails the build, which is the point: the alternative
   is a watch that is about something else and says nothing. */
AETHER_INOTIFY_AGREES(ACCESS);
AETHER_INOTIFY_AGREES(MODIFY);
AETHER_INOTIFY_AGREES(ATTRIB);
AETHER_INOTIFY_AGREES(CLOSE_WRITE);
AETHER_INOTIFY_AGREES(CLOSE_NOWRITE);
AETHER_INOTIFY_AGREES(OPEN);
AETHER_INOTIFY_AGREES(MOVED_FROM);
AETHER_INOTIFY_AGREES(MOVED_TO);
AETHER_INOTIFY_AGREES(CREATE);
AETHER_INOTIFY_AGREES(DELETE);
AETHER_INOTIFY_AGREES(DELETE_SELF);
AETHER_INOTIFY_AGREES(MOVE_SELF);
AETHER_INOTIFY_AGREES(UNMOUNT);
AETHER_INOTIFY_AGREES(Q_OVERFLOW);
AETHER_INOTIFY_AGREES(IGNORED);
AETHER_INOTIFY_AGREES(ONLYDIR);
AETHER_INOTIFY_AGREES(DONT_FOLLOW);
AETHER_INOTIFY_AGREES(EXCL_UNLINK);
AETHER_INOTIFY_AGREES(MASK_ADD);
AETHER_INOTIFY_AGREES(ISDIR);
AETHER_INOTIFY_AGREES(ONESHOT);

/* What an instance is made of, and then it is made. The two flags are the two
   a pipe is made with and they mean the same thing here: whether a read that
   finds nothing waits for something to happen or is told to come back, and
   whether the descriptor goes when this program becomes another. The server
   records both against the pipe end it hands over, so the descriptor that
   comes back is already the one that was asked for and nothing is set here. */
int inotify_init1(int flags) {
    if ((flags & ~(IN_CLOEXEC | IN_NONBLOCK)) != 0)
        return __aether_finish(EINVAL);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_INOTIFY_CREATE,
        .arguments = {(flags & IN_NONBLOCK) != 0 ? AETHER_POSIX_NONBLOCK : 0,
                      (flags & IN_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        /* The server is out of the one resource this costs, which is a
           descriptor; there is no other reason for it to say so here. */
        return __aether_finish(error == EOVERFLOW ? EMFILE : error);
    /* A descriptor the server issued is one of the numbers it issues, and a
       number past that range is not one a request could ever name -- so it is
       not an instance that came back, whatever it is, and handing it to a
       program would be handing it something no call of ours could then be
       made about. */
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EPROTO);
    return (int)control.arguments[0];
}

int inotify_init(void) { return inotify_init1(0); }

/* A watch on one name. The name travels the way a name travels everywhere
   else, because it is one; the instance and the mask ride in the argument
   slots beside it, because neither is. */
int inotify_add_watch(int descriptor, const char *name, uint32_t mask) {
    if (name == NULL)
        return __aether_finish(EFAULT);
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EBADF);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_INOTIFY_ADD_WATCH,
        .arguments = {(uint64_t)(uint32_t)descriptor, (uint64_t)mask}};
    int error = __aether_path_request(&control, name, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    /* A watch is a small number a program holds and hands back to say which
       one it means, so a number that would not survive being read as one is a
       server answering about something else. */
    if (control.arguments[0] > (uint64_t)INT32_MAX)
        return __aether_finish(EPROTO);
    return (int)control.arguments[0];
}

/* Stopping one. The number is the one the add returned, and a negative one is
   not a number this ever issued -- refused here rather than sent, because it
   would be read there as a very large unsigned one and refused for the wrong
   reason. */
int inotify_rm_watch(int descriptor, int watch) {
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EBADF);
    if (watch < 0)
        return __aether_finish(EINVAL);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_INOTIFY_RM_WATCH,
        .arguments = {(uint64_t)(uint32_t)descriptor,
                      (uint64_t)(uint32_t)watch}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}
