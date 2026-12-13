/* `timerfd`: a deadline a program can wait on.

   The third of the four, and the one that shows what the four have in common:
   a timer is nothing but a time and a rule. Nothing ticks, nothing counts down
   and nothing is woken -- the descriptor is readable once the clock has passed
   the deadline, which is a question any caller can ask of the clock at any
   moment. A read of it reports how many times it has gone off since the last
   read, which is worked out by division rather than accumulated.

   Three things about it are worth stating.

   The clock is the caller's choice and is kept, because a deadline means
   nothing without one. `CLOCK_MONOTONIC` is the clock this system keeps.
   `CLOCK_BOOTTIME` differs from it only by counting time the machine spent
   suspended, and nothing here suspends, so the two are the same number always.
   `CLOCK_REALTIME` is the RTC, which counts whole seconds: a deadline on it is
   placed to the second, which is the resolution of the clock the caller asked
   for rather than an approximation of a finer one.

   The two `CLOCK_*_ALARM` variants are refused. They exist to wake a machine
   out of suspend, there is no suspend here, and a program that asked to be
   woken from one would be told it had been when the machine had never slept.

   An absolute time is kept absolute, in the clock's own terms, rather than
   being turned into a distance at the moment it is set. That is what lets
   `timerfd_gettime` answer in the terms the caller set the timer in, and it is
   why the clock has to be kept at all.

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
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/timerfd.h>
#include <time.h>

#include "aether-posix.h"
#include "event-local.h"

/* A time in the terms it was set in, back out of the nanoseconds everything is
   kept in. */
static void put_time(struct timespec *out, uint64_t value) {
    out->tv_sec = (time_t)(value / UINT64_C(1000000000));
    out->tv_nsec = (long)(value % UINT64_C(1000000000));
}

/* Whether a time in the caller's terms is one a `struct timespec` may hold.
   A negative count of either field is not a time, and a nanosecond count of a
   second or more is a time written wrongly -- Linux refuses both rather than
   normalising them. */
static bool time_is_valid(const struct timespec *time) {
    return time->tv_sec >= 0 && time->tv_nsec >= 0 &&
           time->tv_nsec < 1000000000;
}

int timerfd_create(__clockid_t clock, int flags) {
    if ((flags & ~(TFD_CLOEXEC | TFD_NONBLOCK)) != 0)
        return __aether_finish(EINVAL);
    /* The two ALARM variants are refused rather than answered as their
       non-alarm namesakes, for the reason in the note above: the promise they
       carry is about suspend, and a system that cannot suspend cannot keep
       it. */
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME &&
        clock != CLOCK_REALTIME)
        return __aether_finish(ENOTSUP);
    size_t index = 0;
    while (index < (size_t)AETHER_TIMERFD_LIMIT &&
           aether_local_timerfds[index].used)
        ++index;
    if (index == (size_t)AETHER_TIMERFD_LIMIT)
        return __aether_finish(EMFILE);
    int number = __aether_local_allocate(AETHER_LOCAL_TIMERFD, index,
                                         AETHER_LOCAL_FIRST_FD);
    if (number < 0)
        return __aether_finish(EMFILE);
    struct aether_timerfd *timer = &aether_local_timerfds[index];
    timer->used = true;
    timer->references = 1;
    timer->nonblock = (flags & TFD_NONBLOCK) != 0;
    /* BOOTTIME and MONOTONIC are one clock here, and the name the library
       keeps is the one the clock is read by. */
    timer->clock_kind =
        clock == CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    if ((flags & TFD_CLOEXEC) != 0) {
        int value = 1;
        (void)__aether_local_cloexec(number, 1, &value);
    }
    return number;
}

static int timerfd_settime_locked(int descriptor, int flags,
                                  const struct itimerspec *value,
                                  struct itimerspec *oldvalue) {
    struct aether_timerfd *timer = __aether_timerfd_for(descriptor);
    if (timer == NULL)
        return __aether_finish(EBADF);
    if (value == NULL)
        return __aether_finish(EFAULT);
    if ((flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) != 0)
        return __aether_finish(ENOTSUP);
    if (!time_is_valid(&value->it_interval) || !time_is_valid(&value->it_value))
        return __aether_finish(EINVAL);
    /* `TFD_TIMER_CANCEL_ON_SET` asks to be told when the wall clock is set,
       because an absolute deadline on it means something else afterwards.
       This system has no way to set the clock -- there is no `settimeofday`
       and no `clock_settime`, and the wall clock is read from an RTC that
       nothing here writes -- so no step can happen and there is nothing a
       timer could be woken for. Accepting the flag is therefore not a promise
       this system cannot keep: the promise is to report a step, and a step is
       a thing this system cannot do. */
    bool absolute = (flags & TFD_TIMER_ABSTIME) != 0;

    /* What the timer was, before it is changed, reported in the same units the
       caller set it in -- so a caller that set an absolute time reads one
       back. */
    if (oldvalue != NULL) {
        *oldvalue = (struct itimerspec){0};
        if (timer->armed) {
            uint64_t now = 0;
            int error = __aether_timerfd_now(timer->clock_kind, &now);
            if (error != 0)
                return __aether_finish(error);
            uint64_t left = timer->deadline > now ? timer->deadline - now : 0;
            put_time(&oldvalue->it_value,
                     timer->absolute ? timer->deadline : left);
            put_time(&oldvalue->it_interval, timer->interval);
        }
    }

    uint64_t interval = __aether_timerfd_nanoseconds(
        value->it_interval.tv_sec, (uint64_t)value->it_interval.tv_nsec);
    uint64_t when = __aether_timerfd_nanoseconds(
        value->it_value.tv_sec, (uint64_t)value->it_value.tv_nsec);
    timer->absolute = absolute;
    timer->interval = interval;
    if (when == 0) {
        /* A time of zero is how a caller says it wants the timer to stop,
           which is not the same as asking for one due at the epoch -- and the
           epoch is not a time any relative deadline could mean. */
        timer->armed = false;
        timer->deadline = 0;
        return 0;
    }
    if (absolute) {
        timer->deadline = when;
    } else {
        uint64_t now = 0;
        int error = __aether_timerfd_now(timer->clock_kind, &now);
        if (error != 0)
            return __aether_finish(error);
        /* A deadline that would wrap is one no clock will reach, so it is
           placed at the furthest time the clock can hold rather than at a
           small one that would go off at once. */
        timer->deadline = when > UINT64_MAX - now ? UINT64_MAX : now + when;
    }
    timer->armed = true;
    return 0;
}

static int timerfd_gettime_locked(int descriptor, struct itimerspec *value) {
    struct aether_timerfd *timer = __aether_timerfd_for(descriptor);
    if (timer == NULL)
        return __aether_finish(EBADF);
    if (value == NULL)
        return __aether_finish(EFAULT);
    *value = (struct itimerspec){0};
    if (!timer->armed)
        return 0;
    uint64_t now = 0;
    int error = __aether_timerfd_now(timer->clock_kind, &now);
    if (error != 0)
        return __aether_finish(error);
    uint64_t left = timer->deadline > now ? timer->deadline - now : 0;
    /* As with settime, what comes back is in the terms it was set in: an
       absolute timer reports the time it is due at, not the distance to it. */
    put_time(&value->it_value, timer->absolute ? timer->deadline : left);
    put_time(&value->it_interval, timer->interval);
    return 0;
}

int timerfd_settime(int descriptor, int flags, const struct itimerspec *value,
                    struct itimerspec *oldvalue) {
    __aether_timerfd_lock();
    int result = timerfd_settime_locked(descriptor, flags, value, oldvalue);
    if (result == 0)
        __aether_timerfd_notify(__aether_timerfd_for(descriptor));
    __aether_timerfd_unlock();
    return result;
}

int timerfd_gettime(int descriptor, struct itimerspec *value) {
    __aether_timerfd_lock();
    int result = timerfd_gettime_locked(descriptor, value);
    __aether_timerfd_unlock();
    return result;
}
