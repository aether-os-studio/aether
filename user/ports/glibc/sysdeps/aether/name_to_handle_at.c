/* A file by a handle that outlives its name: `name_to_handle_at` and
   `open_by_handle_at`, refused.

   The pair is one idea. On Linux, the first asks the filesystem for a small
   opaque token that names one file and stays valid across renames and across
   the file being closed -- a filesystem identifier, an inode number and a
   generation count. The second turns such a token back into a descriptor, on
   the strength of a descriptor for the filesystem the token came from. What
   they are for is a program that must keep track of a file whose path may
   change under it: systemd's cgroup handling is the caller here.

   This system's server has no such operation. A path is resolved by the server
   each time it is used (`AETHER_POSIX_*`'s three path requests), a file is a
   handle the server hands out for as long as it is open, and there is nothing
   that names a file independently of both -- so there is no token to return
   and none to accept. `ENOSYS`, and not `EINVAL` or `EBADF`: the arguments are
   the caller's and are well formed, and what is missing is the operation.

   **Both names are declared by a header this port installs** -- they are in
   `bits/fcntl-linux.h` under `__USE_GNU` -- and neither existed in the library
   until this file. That is the broken promise the Makefile's header list warns
   about, and it was found the way the warning says it would be: systemd probes
   for the function, is told it is not there, supplies its own `struct
   file_handle` to call the syscall with -- and collides with the one
   `bits/fcntl-linux.h` had already declared. A header that declares a type
   while the library denies the function makes a program's own fallback the
   thing that fails. */

#include <errno.h>
#include <fcntl.h>

int __name_to_handle_at(int dirfd, const char *name, struct file_handle *handle,
                        int *mount_id, int flags) {
    (void)dirfd;
    (void)name;
    (void)handle;
    (void)mount_id;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__name_to_handle_at)
    weak_alias(__name_to_handle_at, name_to_handle_at);

int __open_by_handle_at(int mount_fd, struct file_handle *handle, int flags) {
    (void)mount_fd;
    (void)handle;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__open_by_handle_at)
    weak_alias(__open_by_handle_at, open_by_handle_at);
