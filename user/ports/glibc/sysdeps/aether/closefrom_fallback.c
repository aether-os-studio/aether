/* The half of `closefrom` that walks `/proc/self/fd`, unchanged from Linux's.

   `__closefrom` asks `__close_range` first and only walks the directory when
   that refuses. Here it cannot refuse: `__close_range` is glibc's generic file
   in `io/`, which closes the numbers one at a time and answers yes, and there
   is no kernel call behind it to fail. So this code is unreachable on this
   system as it stands -- and it is still glibc's, not a refusal, for two
   reasons. The reference is a reference, and a link needs a definition; and
   what it does when it runs is not Linux's kernel at all but this port's
   `/proc`, which serves `/proc/self/fd` (`arch-fd_to_filename.h` says why the
   path is that one), so the walk works here as it works there.

   The guard is kept as Linux's keeps it: should a `close_range` that can be
   refused ever arrive, the fallback is already behind it. */

#include <dirent.h>
#include <limits.h>
#include <not-cancel.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Linux's copy does not include this, and does not need to: on the Linux it is
   built for `__ASSUME_CLOSE_RANGE` is 1, so the body below is compiled away and
   `FD_TO_FILENAME_PREFIX` is never wanted. Here the body is live, and the path
   is this port's, which is what the file beside this one is for. */
#include <arch-fd_to_filename.h>

#if !__ASSUME_CLOSE_RANGE

/* Fallback code: iterates over /proc/self/fd, closing each file descriptor
   that fall on the criteria.  If DIRFD_FALLBACK is set, a failure on
   /proc/self/fd open will trigger a fallback that tries to close a file
   descriptor before proceed.  */
_Bool __closefrom_fallback(int from, _Bool dirfd_fallback) {
    int dirfd =
        __open_nocancel(FD_TO_FILENAME_PREFIX, O_RDONLY | O_DIRECTORY, 0);
    if (dirfd == -1) {
        /* Return if procfs can not be opened for some reason.  */
        if ((errno != EMFILE && errno != ENFILE && errno != ENOMEM) ||
            !dirfd_fallback)
            return false;

        /* The closefrom should work even when process can't open new files.  */
        for (int i = from; i < INT_MAX; i++) {
            int r = __close_nocancel(i);
            if (r == 0 || (r == -1 && errno != EBADF))
                break;
        }

        dirfd =
            __open_nocancel(FD_TO_FILENAME_PREFIX, O_RDONLY | O_DIRECTORY, 0);
        if (dirfd == -1)
            return false;
    }

    char buffer[1024];
    bool ret = false;
    while (true) {
        ssize_t ret = __getdents64(dirfd, buffer, sizeof(buffer));
        if (ret == -1)
            goto err;
        else if (ret == 0)
            break;

        /* If any file descriptor is closed it resets the /proc/self position
           read again from the start (to obtain any possible kernel update).  */
        bool closed = false;
        char *begin = buffer, *end = buffer + ret;
        while (begin != end) {
            unsigned short int d_reclen;
            memcpy(&d_reclen, begin + offsetof(struct dirent64, d_reclen),
                   sizeof(d_reclen));
            const char *dname = begin + offsetof(struct dirent64, d_name);
            begin += d_reclen;

            if (dname[0] == '.')
                continue;

            int fd = 0;
            for (const char *s = dname; (unsigned int)(*s) - '0' < 10; s++)
                fd = 10 * fd + (*s - '0');

            if (fd == dirfd || fd < from)
                continue;

            /* We ignore close errors because EBADF, EINTR, and EIO means the
               descriptor has been released.  */
            __close_nocancel(fd);
            closed = true;
        }

        if (closed && __lseek(dirfd, 0, SEEK_SET) < 0)
            goto err;
    }

    ret = true;
err:
    __close_nocancel(dirfd);
    return ret;
}

#endif
