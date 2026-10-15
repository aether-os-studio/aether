/* `ioperm`, which asks for permission to use a machine's I/O ports
   directly. Ports belong to the drivers here, and a program is not given
   one: what it would do with the permission is an instruction the kernel
   would have to trap, and there is no such instruction path. `isadump` and
   `isaset` are what ask. */

#include <errno.h>

int ioperm(unsigned long from, unsigned long number, int turn_on) {
    (void)from;
    (void)number;
    (void)turn_on;
    __set_errno(ENOSYS);
    return -1;
}
