/* `open` -- and, unlike everywhere else in glibc, the name that does the work
   is `__libc_open` rather than a `__openat64` with `AT_FDCWD`.

   The reason is the third argument. Whether it is there at all depends on the
   flags, so the entry point is variadic and the read of the variable part has
   to happen in the function that was called with it; `__openat64` takes its
   mode as an ordinary argument and would have to be told what was never
   passed. So this is the one place the mode is taken off the stack, and
   `openat` below it is the same call with a directory. */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __libc_open(const char *file, int oflag, ...) {
    mode_t mode = 0;
    if (__OPEN_NEEDS_MODE(oflag)) {
        va_list argument;
        va_start(argument, oflag);
        mode = (mode_t)va_arg(argument, int);
        va_end(argument);
    }

    int descriptor = 0;
    int error = __aether_open_at(AT_FDCWD, file, oflag, mode, &descriptor);
    return error != 0 ? __aether_finish(error) : descriptor;
}

libc_hidden_def(__libc_open) weak_alias(__libc_open, __open)
    libc_hidden_weak(__open) weak_alias(__libc_open, open);
