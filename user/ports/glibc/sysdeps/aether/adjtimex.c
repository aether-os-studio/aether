/* The clock discipline, which this system does not have: `adjtimex`,
   `ntp_adjtime`, `ntp_gettimex` and `clock_adjtime`, refused.

   One file for the four because they are one thing. On Linux each is a way of
   asking the kernel to slew, step or read the discipline of a clock -- the
   phase-locked loop that a machine with no atomic reference uses to keep its
   clock approximately right, and the `struct timex` that says what it thinks
   its error is. This system has none of that: the wall clock is an RTC read
   once at boot and advanced by the tick, nothing writes it, and there is no
   loop to trim. See `bits/time.h` for the reading of the RTC and
   `AETHER_POSIX_*`'s clock work for what a program can ask instead.

   So every one of them answers `ENOSYS`. `EINVAL` would be the wrong word:
   the arguments are well formed, and a caller reading `EINVAL` may reasonably
   conclude it passed the wrong ones and try again -- `timesyncd` does exactly
   that kind of retry. `ENOSYS` says the operation is not here, which is true
   and is the end of it.

   **Why they are here at all**, given that a refusal is a function a program
   can link against and nothing more: the headers declare them. `sys/timex.h`
   is the Linux header, installed because `struct timex` is a *layout* that
   software needs to compile -- systemd formats its fields in a header included
   almost everywhere -- and having installed the struct, the four functions it
   declares beside it are the same broken promise this port refuses to make
   everywhere else. `time/Versions` already names `adjtimex` (under `GLIBC_2.0`,
   which this ABI's tag file lowers to `GLIBC_2.2.5`), so the export for that
   one was waiting for a definition; the other three are named in `Versions`
   beside this file. */

#include <errno.h>
#include <sys/timex.h>

int __adjtimex(struct timex *txc) {
    (void)txc;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__adjtimex) weak_alias(__adjtimex, adjtimex);

int __ntp_adjtime(struct timex *txc) {
    (void)txc;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__ntp_adjtime) weak_alias(__ntp_adjtime, ntp_adjtime);

int __ntp_gettimex(struct ntptimeval *ntv) {
    (void)ntv;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__ntp_gettimex) weak_alias(__ntp_gettimex, ntp_gettimex);

int __clock_adjtime(__clockid_t clock_id, struct timex *txc) {
    (void)clock_id;
    (void)txc;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__clock_adjtime) weak_alias(__clock_adjtime, clock_adjtime);
