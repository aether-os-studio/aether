/* `posix_fallocate`, which is the reservation `fallocate` makes under the
   other name.

   glibc's own is an emulation built on the file's *name*: it asks `fstatfs`
   for the filesystem's block size and then writes a byte into every block of
   the range. `fstatfs` here is the server looking up the path the descriptor
   was opened by, and a file with no path -- a memfd, or the temporary file a
   client unlinks as soon as it is made -- has none, so the call came back
   `ENOENT` for a file that was open the whole time: weston's clients reported
   a screen they could not draw and named the directory the buffer was never
   going to be written in.

   None of that is needed. `__fallocate` grows the file to the end of the
   range with the server's truncate, which is the reservation being asked
   for, so this is that call and the answer it gives. */

#include <errno.h>
#include <fcntl.h>

/* `fallocate.c` beside this file. */
extern int __fallocate(int fd, int mode, __off_t offset, __off_t len);

int posix_fallocate(int fd, __off_t offset, __off_t len) {
    if (offset < 0 || len < 0)
        return EINVAL;
    /* A range with no length asks for no room, and does not lengthen the file
       -- which is what the emulation this replaces answers for the request
       everybody makes of it. */
    if (len == 0)
        return 0;
    if (__fallocate(fd, 0, offset, len) != 0)
        return errno;
    return 0;
}
