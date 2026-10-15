/* System-dependent timing definitions.  Linux version, kept here for its
   clock identifiers.

   The `CLOCK_*` numbers are not a private matter between a program and this C
   library: they are what a program passes to `clock_gettime`, and the port's
   implementation (`sysdeps/aether/clock_gettime.c`) reads them. The generic
   header glibc falls back on stops at `CLOCK_MONOTONIC_COARSE`, so a program
   that named `CLOCK_BOOTTIME` -- dbus, or anything that sizes a timeout --
   would not compile against this library at all, and this system has every
   clock `CLOCK_BOOTTIME` means (see that file for what it is a reading of).

   The `__USE_GNU` half of the Linux file is at the bottom, and it is
   `clock_adjtime`: the call that tunes a clock, which this system cannot carry
   out -- the RTC is read and never written. It is declared rather than left
   out because an absent declaration stops a program that only wanted to *name*
   the call, and the refusal belongs at the call; see below, and `adjtimex.c`
   beside this directory's neighbours.

   Copyright (C) 1996-2026 Free Software Foundation, Inc.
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

/*
 * Never include this file directly; use <time.h> instead.
 */

#ifndef _BITS_TIME_H
#define _BITS_TIME_H 1

#include <bits/types.h>

/* ISO/IEC 9899:1999 7.23.1: Components of time
   The macro `CLOCKS_PER_SEC' is an expression with type `clock_t' that is
   the number per second of the value returned by the `clock' function.  */
/* CAE XSH, Issue 4, Version 2: <time.h>
   The value of CLOCKS_PER_SEC is required to be 1 million on all
   XSI-conformant systems. */
#define CLOCKS_PER_SEC ((__clock_t)1000000)

#if (!defined __STRICT_ANSI__ || defined __USE_POSIX) && !defined __USE_XOPEN2K
/* Even though CLOCKS_PER_SEC has such a strange value CLK_TCK
   presents the real value for clock ticks per second for the system.  */
extern long int __sysconf(int);
#define CLK_TCK ((__clock_t)__sysconf(2)) /* 2 is _SC_CLK_TCK */
#endif

#ifdef __USE_POSIX199309
/* Identifier for system-wide realtime clock.  */
#define CLOCK_REALTIME 0
/* Monotonic system-wide clock.  */
#define CLOCK_MONOTONIC 1
/* High-resolution timer from the CPU.  */
#define CLOCK_PROCESS_CPUTIME_ID 2
/* Thread-specific CPU-time clock.  */
#define CLOCK_THREAD_CPUTIME_ID 3
/* Monotonic system-wide clock, not adjusted for frequency scaling.  */
#define CLOCK_MONOTONIC_RAW 4
/* Identifier for system-wide realtime clock, updated only on ticks.  */
#define CLOCK_REALTIME_COARSE 5
/* Monotonic system-wide clock, updated only on ticks.  */
#define CLOCK_MONOTONIC_COARSE 6
/* Monotonic system-wide clock that includes time spent in suspension.  */
#define CLOCK_BOOTTIME 7
/* Like CLOCK_REALTIME but also wakes suspended system.  */
#define CLOCK_REALTIME_ALARM 8
/* Like CLOCK_BOOTTIME but also wakes suspended system.  */
#define CLOCK_BOOTTIME_ALARM 9
/* Like CLOCK_REALTIME but in International Atomic Time.  */
#define CLOCK_TAI 11

/* Flag to indicate time is absolute.  */
#define TIMER_ABSTIME 1
#endif

/* The `__USE_GNU` half of the Linux file, which is `clock_adjtime`. It was
   left out of this copy once, and it is here now: leaving it out is a reason
   to *refuse* the call and not a reason to withhold its name, which is what
   `bits/sched.h` records at length about the namespace flags. A declaration
   that is absent stops the build of software that never meant to tune a clock
   -- systemd asks for this one while doing nothing of the kind -- and a
   declaration beside a function that answers `ENOSYS` is told the truth at the
   call. `adjtimex.c` is that function.

   The `__USE_TIME64_REDIRECTS` half is kept exactly as upstream has it, though
   this library is 64-bit throughout and never takes that branch: a copy that
   drops a branch is a copy that drifts. */
#ifdef __USE_GNU
#include <bits/timex.h>

__BEGIN_DECLS

/* Tune a POSIX clock.  */
extern int clock_adjtime(__clockid_t __clock_id, struct timex *__utx) __THROW
    __nonnull((2));

#ifdef __USE_TIME64_REDIRECTS
#if defined(__REDIRECT_NTH)
extern int __REDIRECT_NTH(clock_adjtime,
                          (__clockid_t __clock_id, struct timex *__utx),
                          __clock_adjtime64) __nonnull((2));
#else
#define clock_adjtime __clock_adjtime64
#endif
#endif

__END_DECLS
#endif

#endif /* bits/time.h */
