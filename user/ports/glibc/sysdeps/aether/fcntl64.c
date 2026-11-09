/* `fcntl`, which is a small number of questions about a descriptor.

   Aether keeps two flag words for every open descriptor, and POSIX's `fcntl`
   is the call that sets and reads them. The descriptor's own word is
   close-on-exec and nothing else, and it belongs to the descriptor: two
   descriptors made by `dup` may differ. The description's word says which way
   the descriptor may be used and whether it is append or non-blocking, and it
   belongs to the description, which is what makes it survive a `dup`. Both
   travel to a program as Linux's flags, so the translation is a bit at a time
   in each direction.

   Descriptor flags, duplication, memfd seals and process-owned record locks
   are answered. Unknown commands are refused with `EINVAL`. Record locks are
   held by the POSIX server across all opens of a file and released on close;
   fork shares descriptions but does not inherit these locks.

   The two getters cost no request. A process's own view of its descriptors is
   a page it already has, and it carries both words; the two setters are
   requests, and so is the duplicate, which is the server's to perform since
   the numbers are the server's.

   This is the Linux port's `fcntl64.c`, aliases and all: on a machine whose
   offsets are already 64 bits, `fcntl` and `fcntl64` are one function, and
   `__fcntl`, `__fcntl64`, `fcntl`, `fcntl64` and the hidden name are all names
   for the one below. `fcntl.c` beside this file is upstream's other half of
   that arrangement -- the half that holds the code on a machine where the two
   differ -- and it is here, empty, so that the generic stub that would
   otherwise define `__fcntl` is not compiled.

   Copyright (C) 2000-2026 Free Software Foundation, Inc.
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

#define fcntl __no_decl_fcntl
#define __fcntl __no_decl___fcntl
#include <fcntl.h>
#undef fcntl
#undef __fcntl

#include <errno.h>
#include <asm/sockios.h>
#include <stdarg.h>
#include <sys/ioctl.h>

#include <aether/posix.h>
#include <aether/syscall.h>

#include "aether-cdev.h"
#include "aether-card.h"
#include "aether-libc.h"
#include "aether-posix.h"
#include "event-local.h"

/* The descriptor's own flags, which are Linux's `FD_*`. */
static int descriptor_flags(uint32_t flags) {
    return (flags & AETHER_POSIX_FD_CLOEXEC) != 0 ? FD_CLOEXEC : 0;
}

/* The description's flags, which are Linux's `O_*`. A description that may be
   read and written is `O_RDWR`, and one that may do neither -- a descriptor
   opened with `O_PATH` -- is answered as read-only, which is the closest of
   the three and what `open` was told. */
static int open_flags(uint32_t status) {
    uint32_t access = status & (AETHER_POSIX_READ | AETHER_POSIX_WRITE);
    int flags = access == AETHER_POSIX_READ    ? O_RDONLY
                : access == AETHER_POSIX_WRITE ? O_WRONLY
                                               : O_RDWR;
    if ((status & AETHER_POSIX_APPEND) != 0)
        flags |= O_APPEND;
    if ((status & AETHER_POSIX_NONBLOCK) != 0)
        flags |= O_NONBLOCK;
    if ((status & AETHER_POSIX_ASYNC) != 0)
        flags |= O_ASYNC;
    return flags;
}

int __libc_fcntl64(int fd, int command, ...) {
    if (fd < 0)
        return __aether_finish(EBADF);

    switch (command) {
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW: {
        va_list arguments;
        va_start(arguments, command);
        struct flock *lock = va_arg(arguments, struct flock *);
        va_end(arguments);
        if (lock == NULL)
            return __aether_finish(EFAULT);
        if (lock->l_type < F_RDLCK || lock->l_type > F_UNLCK ||
            lock->l_whence < SEEK_SET || lock->l_whence > SEEK_END)
            return __aether_finish(EINVAL);
        int ofd = command == F_OFD_GETLK || command == F_OFD_SETLK ||
                  command == F_OFD_SETLKW;
        int query = command == F_GETLK || command == F_OFD_GETLK;
        int wait = command == F_SETLKW || command == F_OFD_SETLKW;
        if (ofd && lock->l_pid != 0)
            return __aether_finish(EINVAL);
        _Static_assert(F_RDLCK == AETHER_POSIX_RECORD_READ &&
                           F_WRLCK == AETHER_POSIX_RECORD_WRITE &&
                           F_UNLCK == AETHER_POSIX_RECORD_UNLOCK,
                       "record lock types match the protocol");
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_RECORD_LOCK,
            .arguments = {(uint64_t)(uint32_t)fd,
                          (query ? AETHER_POSIX_RECORD_QUERY : 0U) |
                              (ofd ? AETHER_POSIX_RECORD_OFD : 0U),
                          (uint64_t)lock->l_type, (uint64_t)lock->l_whence,
                          (uint64_t)lock->l_start, (uint64_t)lock->l_len}};
        int error;
        /* Waiting here leaves server workers available to the process that
           holds the lock. The timed futex wait permits signal interruption.
           Cycle detection between blocking record-lock requests is absent. */
        for (;;) {
            control.status = 0;
            error = __aether_posix_request(&control, 0, 0, NULL, NULL);
            if (error != EAGAIN || !wait)
                break;
            int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (now < 0)
                return __aether_finish(__aether_errno((int)now));
            uint32_t word = 0;
            int waited = aether_futex_wait(&word, 0, (uint64_t)now + 10000000);
            if (waited != AETHER_TIMED_OUT && waited != AETHER_OK)
                return __aether_finish(__aether_errno(waited));
        }
        if (error == 0 && query) {
            lock->l_type = (short)control.arguments[2];
            if (lock->l_type != F_UNLCK) {
                lock->l_whence = SEEK_SET;
                lock->l_start = (off_t)control.arguments[3];
                lock->l_len = (off_t)control.arguments[4];
                lock->l_pid = (pid_t)control.arguments[5];
            }
        }
        return __aether_finish(error);
    }
    case F_SETOWN: {
        va_list arguments;
        va_start(arguments, command);
        int owner = va_arg(arguments, int);
        va_end(arguments);
        return __ioctl(fd, FIOSETOWN, &owner);
    }
    case F_GETOWN: {
        int owner;
        return __ioctl(fd, FIOGETOWN, &owner) == 0 ? owner : -1;
    }
    case F_GETFD: {
        /* The close-on-exec bit of a number the library issued is the
           library's to answer for: the object behind it has no description to
           carry the bit, and the server was never told the number. */
        int value = 0;
        if (__aether_local_cloexec(fd, 0, &value))
            return value ? FD_CLOEXEC : 0;
        __attribute__((fallthrough));
    }
    case F_GETFL: {
        int local_flags;
        if (command == F_GETFL && __aether_local_status(fd, 0, &local_flags))
            return local_flags;
        int error = __aether_connect();
        if (error != 0)
            return __aether_finish(error);
        struct aether_posix_snapshot snapshot;
        error = __aether_posix_state((uint32_t)fd, &snapshot);
        /* A descriptor the view holds no object for is one this process has
           never opened, which is what `EBADF` says. */
        if (error != 0 || snapshot.object == 0)
            return __aether_finish(error != 0 ? error : EBADF);
        return command == F_GETFD ? descriptor_flags(snapshot.descriptor_flags)
                                  : open_flags(snapshot.status_flags);
    }
    case F_SETFD:
    case F_SETFL: {
        va_list arguments;
        va_start(arguments, command);
        int flags = va_arg(arguments, int);
        va_end(arguments);

        uint32_t translated;
        if (command == F_SETFD) {
            if ((flags & ~FD_CLOEXEC) != 0)
                return __aether_finish(EINVAL);
            int value = (flags & FD_CLOEXEC) != 0 ? 1 : 0;
            if (__aether_local_cloexec(fd, 1, &value))
                return 0;
            translated =
                (flags & FD_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0;
        } else {
            if ((flags & ~(O_ACCMODE | O_APPEND | O_NONBLOCK | O_ASYNC)) != 0)
                return __aether_finish(EINVAL);
            if (__aether_local_status(fd, 1, &flags))
                return 0;
            translated =
                ((flags & O_APPEND) != 0 ? AETHER_POSIX_APPEND : 0) |
                ((flags & O_NONBLOCK) != 0 ? AETHER_POSIX_NONBLOCK : 0) |
                ((flags & O_ASYNC) != 0 ? AETHER_POSIX_ASYNC : 0);
        }

        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = command == F_SETFD ? AETHER_POSIX_FD_SETFD
                                            : AETHER_POSIX_FD_SETFL,
            .arguments = {(uint64_t)(uint32_t)fd, translated}};
        return __aether_finish(
            __aether_posix_request(&control, 0, 0, NULL, NULL));
    }
    case F_GET_SEALS: {
        uint32_t seals = 0;
        int error =
            __aether_memfd_seals(fd, AETHER_POSIX_MEMFD_GET_SEALS, 0, &seals);
        return error == 0 ? (int)seals : __aether_finish(error);
    }
    case F_ADD_SEALS: {
        va_list arguments;
        va_start(arguments, command);
        int seals = va_arg(arguments, int);
        va_end(arguments);
        if (seals < 0)
            return __aether_finish(EINVAL);
        uint32_t ignored = 0;
        int error = __aether_memfd_seals(fd, AETHER_POSIX_MEMFD_ADD_SEALS,
                                         (uint32_t)seals, &ignored);
        return error == 0 ? 0 : __aether_finish(error);
    }
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        va_list arguments;
        va_start(arguments, command);
        int minimum = va_arg(arguments, int);
        va_end(arguments);
        if (minimum < 0)
            return __aether_finish(EINVAL);

        /* One of the library's own descriptors is copied here rather than by
           the server, which has never heard of the number: what the copy
           duplicates is an object the library holds, and the second number on
           it is a library number like the first. `F_DUPFD_CLOEXEC` is the
           difference between the two commands and is a bit on the copy rather
           than a different copy. */
        int copy = 0;
        int local = __aether_local_dup(fd, minimum, 0, &copy);
        if (local < 0)
            return __aether_finish(EMFILE);
        if (local > 0) {
            if (command == F_DUPFD_CLOEXEC) {
                int value = 1;
                (void)__aether_local_cloexec(copy, 1, &value);
            }
            return copy;
        }

        if (fd >= (int)AETHER_POSIX_FD_LIMIT ||
            minimum >= (int)AETHER_POSIX_FD_LIMIT)
            return __aether_finish(EINVAL);

        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_FD_DUP,
            .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)minimum, 0,
                          command == F_DUPFD_CLOEXEC ? AETHER_POSIX_FD_CLOEXEC
                                                     : 0}};
        int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        if (error != 0)
            /* The server's limit is reached when every descriptor is taken,
               and a caller asking to duplicate one is asking for a new
               descriptor: the number it wants to hear is `EMFILE`. */
            return __aether_finish(error == EOVERFLOW ? EMFILE : error);
        /* A copy of a card is a second name for one connection, and this is
           the copy glibc's own `dup` makes -- it is `F_DUPFD` here -- so a
           compositor that dups its card descriptor for its event loop is told
           about it by this and by nothing else. See `dup3.c`. */
        copy = (int)control.arguments[0];
        __aether_card_dup(fd, copy);
        __aether_cdev_dup(fd, copy);
        return copy;
    }
    default:
        return __aether_finish(EINVAL);
    }
}
libc_hidden_def(__libc_fcntl64) strong_alias(__libc_fcntl64, __fcntl64)
    libc_hidden_weak(__fcntl64) weak_alias(__libc_fcntl64, fcntl64);
#ifdef __OFF_T_MATCHES_OFF64_T
weak_alias(__libc_fcntl64, __libc_fcntl) weak_alias(__libc_fcntl64, __fcntl)
    weak_alias(__libc_fcntl64, __GI___fcntl) weak_alias(__libc_fcntl64, fcntl)
#endif
