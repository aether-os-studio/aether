/* `iopl`, the whole-machine half of `ioperm` beside this file, and refused
   for the same reason. `hwclock` and `libpciaccess` are what ask. */

#include <errno.h>

int iopl(int level) {
    (void)level;
    __set_errno(ENOSYS);
    return -1;
}
