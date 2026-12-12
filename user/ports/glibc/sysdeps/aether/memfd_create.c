/* `memfd_create`, which is an anonymous file with a name and nothing behind it.

   glibc's own is `sysdeps/unix/sysv/linux/memfd_create.c` and it is the
   kernel's call in one line. There is no such call here: what a memfd is in
   this system is a *memory object* the server keeps a file around -- the
   request is the port's own `MEMFD_CREATE`, the name travels as the request's
   memory the way a path does, and the two creation flags are the whole of the
   argument. `bits/mman-shared.h` beside this file declares it as one of the
   entry points the port provides; until this file existed that was a promise
   the directory did not keep.

   The descriptor is the server's, counted the way every other one is, which is
   why the reply's first argument is read exactly as `__aether_open_at` reads
   it and the same `EMFILE`/`EPROTO` answers apply. */

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>

#include "aether-posix.h"

static int create(const char *name, uint64_t flags) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation =
                                               AETHER_POSIX_MEMFD_CREATE,
                                           .arguments = {flags}};
    struct aether_completion details;
    aether_handle_t file = 0;
    int error = __aether_path_request(&control, name, &details, &file);
    /* A reply may carry a mapping of the file; nothing here keeps one, because
       this library reads and writes through the server. */
    if (file != 0)
        (void)aether_destroy_handle(file);
    if (error != 0)
        return __aether_finish(error == EOVERFLOW ? EMFILE : error);
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EPROTO);
    return (int)control.arguments[0];
}

int memfd_create(const char *name, unsigned int flags) {
    /* The backing of an ordinary memfd already permits executable mappings. */
    if ((flags & ~(unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_EXEC)) !=
        0)
        return __aether_finish(EINVAL);
    return create(name,
                  ((flags & MFD_CLOEXEC) != 0 ? AETHER_POSIX_MFD_CLOEXEC : 0) |
                      ((flags & MFD_ALLOW_SEALING) != 0
                           ? AETHER_POSIX_MFD_ALLOW_SEALING
                           : 0));
}

int __aether_fs_context_create(const char *name) {
    return create(name, AETHER_POSIX_MFD_CLOEXEC | AETHER_POSIX_MFD_FS_CONTEXT);
}
