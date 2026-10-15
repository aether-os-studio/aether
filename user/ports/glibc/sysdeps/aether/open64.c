/* `open64`, which is `open`: an offset is 64-bit here whichever name is used,
   and the two entry points are the same request. */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __libc_open64(const char *file, int oflag, ...) {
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

strong_alias(__libc_open64, __open64) libc_hidden_def(__open64)
    weak_alias(__libc_open64, open64);
