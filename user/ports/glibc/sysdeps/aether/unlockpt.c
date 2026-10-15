/* `unlockpt`: let the slave of a pseudoterminal pair be opened.

   On Linux this is one `ioctl` -- `TIOCSPTLCK` with a zero -- and it is the
   same call here, for the same reason `ptsname.c` beside this file is: the
   port's `ioctl.c` translates that request into the server's own
   `AETHER_POSIX_PTY_UNLOCK`, which is an operation the server has. So this
   file holds the whole of what the call is, in glibc's Linux shape, including
   its one correction: a descriptor that is not a master is `ENOTTY` from the
   server and `EINVAL` to the caller, which is what POSIX asks for.

   What answers the name without this file is `login/unlockpt.c`, which is a
   stub -- and a **stub does not reach the shared library**: `stub_warning`
   puts its message in a section of its own, glibc's build drops that section
   with `-R .gnu.glibc-stub.unlockpt` (see `libc_pic.opts` in the build), and
   the symbol goes with it. So `unlockpt` was in `libc.a` and not in
   `libc.so.6`, and systemd's link stopped on the name. Answering it for real
   is better than exporting the stub, and the server makes that possible. */

#include <errno.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>

int unlockpt(int fd) {
    int unlock = 0;

    int result = __ioctl(fd, TIOCSPTLCK, &unlock);
    if (result != 0 && errno == ENOTTY)
        /* POSIX mandates EINVAL for non-ptmx descriptors.  */
        __set_errno(EINVAL);
    return result;
}
libc_hidden_def(unlockpt)
