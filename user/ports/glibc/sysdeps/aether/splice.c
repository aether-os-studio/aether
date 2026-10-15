/* Moving bytes between two descriptors without copying them through a
   program: `splice`, `tee` and `vmsplice`, refused.

   The three are one idea and belong in one file. `splice` moves data from one
   descriptor to another inside the kernel, optionally at an offset, and
   `vmsplice` is its other end -- pages from the caller's own memory instead of
   a descriptor. `tee` duplicates what is in a pipe without consuming it, which
   is why it takes two pipe descriptors and no offsets. What they are for is a
   program that pipes a large amount of data between two things it does not
   want to move through its address space: `cat`, `cp`, and every proxy.

   This system has no operation for any of them, and the honest answer is a
   refusal rather than an emulation: a `read`/`write` loop is *not* the same
   call -- it copies through the caller, it cannot keep a pipe's atomicity, and
   it consumes from `tee`'s source, which is the one thing `tee` exists not to
   do. `ENOSYS`, and the caller is told that rather than given a slow version of
   something else.

   **They are here because the header declares them.** `<fcntl.h>` includes
   `bits/fcntl-linux.h`, which declares all three under `__USE_GNU`, so a
   program could always write the call and could never link it -- the failure
   the Makefile's header list calls worse than a missing header, because it
   builds and then stops at the link. See `name_to_handle_at.c` beside this
   file for what that costs when the program supplies its own fallback. */

#include <errno.h>
#include <fcntl.h>
#include <sys/uio.h>

__ssize_t __splice(int fd_in, __off64_t *off_in, int fd_out, __off64_t *off_out,
                   size_t len, unsigned int flags) {
    (void)fd_in;
    (void)off_in;
    (void)fd_out;
    (void)off_out;
    (void)len;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__splice) weak_alias(__splice, splice);

__ssize_t __tee(int fd_in, int fd_out, size_t len, unsigned int flags) {
    (void)fd_in;
    (void)fd_out;
    (void)len;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__tee) weak_alias(__tee, tee);

__ssize_t __vmsplice(int fd, const struct iovec *iov, size_t count,
                     unsigned int flags) {
    (void)fd;
    (void)iov;
    (void)count;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__vmsplice) weak_alias(__vmsplice, vmsplice);
