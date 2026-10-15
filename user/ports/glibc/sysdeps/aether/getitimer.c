/* `getitimer`: how much of an interval timer is left, and how often it fires.

   The three interval timers are the process's and always exist, so there is
   nothing to create and nothing to name -- `which` says one of three and the
   server keeps all three. The setting is not a pair of numbers in the reply's
   argument slots; it comes back in the region, because a time is two words and
   there are two times.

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
#include <sys/time.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Set *VALUE to the current setting of timer WHICH.
   Return 0 on success, -1 on errors.  */
int __getitimer(enum __itimer_which which, struct itimerval *value) {
    if (value == NULL || (int)which < 0 || (int)which > 2)
        return __aether_finish(EINVAL);

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return __aether_finish(error);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETITIMER,
                                           .arguments = {(uint64_t)(int)which}};
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   capacity, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);

    const struct aether_posix_itimerval *setting = address;
    value->it_interval.tv_sec = setting->interval_seconds;
    value->it_interval.tv_usec = setting->interval_microseconds;
    value->it_value.tv_sec = setting->value_seconds;
    value->it_value.tv_usec = setting->value_microseconds;
    return 0;
}

weak_alias(__getitimer, getitimer)
