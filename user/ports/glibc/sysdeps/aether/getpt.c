/* `posix_openpt` and `getpt`: the master of a new pseudoterminal pair.

   On Linux this is one `open` of `/dev/ptmx`, and it is the same call here:
   the server's own node table names the multiplexer, and opening it is what
   makes the pair and publishes its slave as `/dev/pts/N`. So this file holds
   the whole of what the call is.

   What answers these names without it is `login/getpt.c`, which is a stub --
   and a stub does not reach the shared library: `stub_warning` puts its
   message in a section glibc's build drops, and the symbol goes with it, so
   `posix_openpt` was in `libc.a` and not in `libc.so.6`. `unlockpt.c` and
   `ptsname.c` beside this file are here for the same reason. */

#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

int __posix_openpt(int oflag) { return __open("/dev/ptmx", oflag); }
libc_hidden_def(__posix_openpt) weak_alias(__posix_openpt, posix_openpt)

    int __getpt(void) {
    return __posix_openpt(O_RDWR);
}
libc_hidden_def(__getpt) weak_alias(__getpt, getpt)
