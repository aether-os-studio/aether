/* Give a set-user-ID program three open descriptors, or refuse to start it.

   The Linux version of this file lives in `csu/` and is replaced here for one
   reason: it decides that a descriptor is "not open" by opening either
   `/dev/null` or `/dev/full` and comparing the result's `st_rdev` against a
   constant from <device-nrs.h>. Aether has `/dev/null` -- the posix server
   publishes it at 1:3 before any driver has started -- and has no `/dev/full`
   at all, so the second half of that test has nothing to open.

   What the check is for is unchanged. A program that is about to run with
   someone else's privileges must not inherit a descriptor it did not open
   itself, so each of the three standard ones is looked at, and any that is not
   open gets `/dev/null` on it -- and then the descriptor is *checked*, because
   a program that ended up with a terminal or a socket where it expected
   nothing is the situation this exists to prevent.

   The check is by device number, which is the one thing about `/dev/null` that
   distinguishes it from every other file: `AETHER_DEVICE_NULL` is major 1,
   minor 3 in the encoding the rest of this port uses, and a descriptor whose
   `st_rdev` is not that is not `/dev/null` whatever it is called. */

#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <not-cancel.h>

#include <aether/posix.h>

/* No instruction is available that is guaranteed to fault, so the loop that
   the Linux version aborts through stays a loop. */
#define ABORT_INSTRUCTION

static void check_one_fd(int fd, int mode) {
    /* Whether the descriptor is open at all is asked of the kernel, not of the
       library: `fcntl` on a closed descriptor is `EBADF` and nothing else is
       interesting here. */
    if (__builtin_expect(__fcntl64_nocancel(fd, F_GETFD, 0), 0) != -1 ||
        errno != EBADF)
        return;

    int nullfd = __open_nocancel(_PATH_DEVNULL, mode, 0);

    /* The descriptor is checked after it is filled, and the half of that which
       matters is that the *number* is the one that was asked for: if the
       program had something else on fd 0 or 1, opening `/dev/null` would hand
       back a descriptor somewhere else and leave the inherited one in place. */
    struct __stat64_t64 st;
    if (__glibc_unlikely(nullfd != fd) ||
        __glibc_likely(__fstat64_time64(fd, &st) != 0) ||
        __glibc_unlikely(S_ISCHR(st.st_mode) == 0) ||
        st.st_rdev != makedev(AETHER_DEVICE_MAJOR(AETHER_DEVICE_NULL),
                              AETHER_DEVICE_MINOR(AETHER_DEVICE_NULL)))
        while (1)
            /* We cannot even give an error message here since it would run
               into the same problems. */
            ABORT_INSTRUCTION;
}

void __libc_check_standard_fds(void) {
    /* The modes are the ones the Linux version uses and are not the access the
       descriptor will have: they are what the *open* is asked for, and the
       point is that a descriptor that had been opened for something else is
       replaced by one with a single, known meaning. */
    check_one_fd(STDIN_FILENO, O_WRONLY | O_NOFOLLOW);
    check_one_fd(STDOUT_FILENO, O_RDONLY | O_NOFOLLOW);
    check_one_fd(STDERR_FILENO, O_RDONLY | O_NOFOLLOW);
}
