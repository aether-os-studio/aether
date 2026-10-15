/* `cfsetspeed`, which is `cfsetospeed` and `cfsetispeed` in one call.

   It is a file of its own in glibc (`termios/cfsetspeed.c`), and so it is
   here: the name is a routine of its own in `termios/Makefile`, so a file of
   the same name beside this one is what the build looks for. Both versions
   Linux exports it under are pinned the way `speed.c` pins its four, and for
   the same reason -- see the comment there. */

#include <shlib-compat.h>
#include <termios.h>

int __cfsetspeed(struct termios *termios_p, speed_t speed) {
    termios_p->c_ispeed = speed;
    termios_p->c_ospeed = speed;
    return 0;
}
libc_hidden_def(__cfsetspeed)
    versioned_symbol(libc, __cfsetspeed, cfsetspeed, GLIBC_2_42);
#if SHLIB_COMPAT(libc, GLIBC_2_2_5, GLIBC_2_42)
compat_symbol(libc, __cfsetspeed, cfsetspeed, GLIBC_2_2_5);
#endif
