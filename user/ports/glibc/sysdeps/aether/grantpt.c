/* `grantpt`: the slave of a pair is the caller's to open.

   On Linux this is one `ioctl` -- `TIOCGPTN`, which asks the master for its
   pair's number and fails on anything that is not one -- and it is the same
   call here, for the same reason `unlockpt.c` beside this file is: the port's
   `ioctl.c` carries that request to the server. Nothing is changed by it, and
   nothing needs to be: the node is made with its owner and mode when the pair
   is made, so what is left of the call is the check that it was a master. */

#include <errno.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>

int grantpt(int fd) {
    unsigned int number = 0;
    int result = __ioctl(fd, TIOCGPTN, &number);
    if (result != 0 && errno == ENOTTY)
        /* POSIX mandates EINVAL for non-ptmx descriptors.  */
        __set_errno(EINVAL);
    return result;
}
libc_hidden_def(grantpt)
