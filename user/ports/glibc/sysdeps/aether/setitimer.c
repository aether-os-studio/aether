/* `setitimer`: arm one of the process's three interval timers.

   The new setting goes out in the region and the old one comes back in the
   same region, which is one request rather than two: the server reads what it
   is being asked for and then writes what it replaced, before either can
   change. A value of zero disarms -- the server reads that as no deadline
   rather than as a deadline now.

   Copyright (C) 1993-2026 Free Software Foundation, Inc.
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
#include <string.h>
#include <sys/time.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* A timeval's microseconds are a fraction of its second and nothing else; a
   count that is not one is a mistake the caller should hear about. */
static int fractional(const struct timeval *value) {
    return value->tv_usec >= 0 && value->tv_usec < 1000000;
}

/* Set the timer WHICH to *NEW.  If OLD is not NULL,
   set *OLD to the old value of timer WHICH.
   Returns 0 on success, -1 on errors.  */
int __setitimer(enum __itimer_which which, const struct itimerval *new,
                struct itimerval *old) {
    if (new == NULL || (int)which < 0 || (int)which > 2)
        return __aether_finish(EINVAL);
    if (!fractional(&new->it_interval) || !fractional(&new->it_value))
        return __aether_finish(EINVAL);

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return __aether_finish(error);

    const struct aether_posix_itimerval setting = {
        new->it_interval.tv_sec, new->it_interval.tv_usec, new->it_value.tv_sec,
        new->it_value.tv_usec};
    memcpy(address, &setting, sizeof(setting));

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_SETITIMER,
                                           .arguments = {(uint64_t)(int)which}};
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   capacity, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);

    if (old != NULL) {
        const struct aether_posix_itimerval *previous = address;
        old->it_interval.tv_sec = previous->interval_seconds;
        old->it_interval.tv_usec = previous->interval_microseconds;
        old->it_value.tv_sec = previous->value_seconds;
        old->it_value.tv_usec = previous->value_microseconds;
    }
    return 0;
}

weak_alias(__setitimer, setitimer)
