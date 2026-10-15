/* `faccessat`, which asks whether a file could be used rather than who may use
   it.

   There are no users here. Every program runs as the same identity and every
   file belongs to it, so the owner, group and other bits are the same bits,
   and of them only the execute ones can ever refuse anything: a read or a
   write either finds the file or does not. What is left of the question is the
   one `switch_root(8)` asks before it moves a program onto a new root -- may
   this be run? -- and that is the whole of what this answers.

   The rule is the one the working library next door uses for the same
   question: the file must be there, and it must be a directory or have an
   execute bit of some kind. It is deliberately not a comparison against the
   caller's identity -- this port's `getuid` has no answer to give, and one
   built on it would report a file as unreadable because of an owner that
   nothing on this system can differ from.

   The flags are the names for "which file is meant" and are checked here
   rather than by the server, which is asked about one file and told which one
   as part of its request. */

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "aether-posix.h"

/* Whether `mode` is granted on a file that is known to be there. */
static int permitted(const struct stat64 *status, int mode) {
    if (mode == F_OK)
        return 0;
    /* Reading and writing are not refused by anything on this system, and a
       directory is entered rather than run. */
    if ((mode & (R_OK | W_OK)) != 0)
        return 0;
    if (S_ISDIR(status->st_mode))
        return 0;
    return (status->st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0 ? 0 : EACCES;
}

int __faccessat(int fd, const char *file, int mode, int flag) {
    if (file == NULL || (mode & ~(R_OK | W_OK | X_OK | F_OK)) != 0 ||
        (flag & ~(AT_SYMLINK_NOFOLLOW | AT_EACCESS | AT_EMPTY_PATH)) != 0)
        return __aether_finish(EINVAL);
    if (fd < 0 && fd != AT_FDCWD)
        return __aether_finish(EBADF);

    struct stat64 status;
    int error;
    if ((flag & AT_EMPTY_PATH) != 0 && file[0] == '\0')
        error = fd == AT_FDCWD ? __aether_path_stat(AT_FDCWD, ".", 0,
                                                    (struct stat *)&status)
                               : __aether_fd_stat(fd, (struct stat *)&status);
    else
        error = __aether_path_stat(fd, file, (flag & AT_SYMLINK_NOFOLLOW) != 0,
                                   (struct stat *)&status);
    if (error != 0)
        return __aether_finish(error);
    return __aether_finish(permitted(&status, mode));
}
weak_alias(__faccessat, faccessat)
