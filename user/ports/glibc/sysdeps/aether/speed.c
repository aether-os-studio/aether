/* The terminal-speed functions, under both of the names Linux exports them at.

   Linux re-released these in glibc 2.42, when `struct termios` grew the two
   fields that hold a rate: the new entry points read `c_ispeed` and `c_ospeed`
   and the old ones kept reading the four-bit `CBAUD` field of `c_cflag`. This
   system's termios is the new shape -- `aether-terminal.c` says the rate lives
   in `c_ispeed` and `c_ospeed` and that what crosses to the server is 38400
   rather than a code -- so the new entry points are the ones that mean
   something here, and both names are answered with them. A program that asks
   for the older name is told the rate this system's terminal has rather than
   a legacy re-encoding of it, which is the only answer there is.

   The rate a program *sets* is stored and nothing else happens to it: this
   system's `tcsetattr` compares `c_cflag` against the mode its terminals are
   in, and Linux's `CBAUD` bits are not part of that, so writing them here
   would be the difference between a call that is obeyed and one that is
   refused. There is one rate, and it is the terminal's; see `tcsetattr.c`
   for what the call does with it. */

#include <shlib-compat.h>
#include <termios.h>

speed_t __cfgetospeed(const struct termios *termios_p) {
    return termios_p->c_ospeed;
}
libc_hidden_def(__cfgetospeed)
    versioned_symbol(libc, __cfgetospeed, cfgetospeed, GLIBC_2_42);
#if SHLIB_COMPAT(libc, GLIBC_2_2_5, GLIBC_2_42)
compat_symbol(libc, __cfgetospeed, cfgetospeed, GLIBC_2_2_5);
#endif

speed_t __cfgetispeed(const struct termios *termios_p) {
    return termios_p->c_ispeed;
}
libc_hidden_def(__cfgetispeed)
    versioned_symbol(libc, __cfgetispeed, cfgetispeed, GLIBC_2_42);
#if SHLIB_COMPAT(libc, GLIBC_2_2_5, GLIBC_2_42)
compat_symbol(libc, __cfgetispeed, cfgetispeed, GLIBC_2_2_5);
#endif

int __cfsetospeed(struct termios *termios_p, speed_t speed) {
    termios_p->c_ospeed = speed;
    return 0;
}
libc_hidden_def(__cfsetospeed)
    versioned_symbol(libc, __cfsetospeed, cfsetospeed, GLIBC_2_42);
#if SHLIB_COMPAT(libc, GLIBC_2_2_5, GLIBC_2_42)
compat_symbol(libc, __cfsetospeed, cfsetospeed, GLIBC_2_2_5);
#endif

int __cfsetispeed(struct termios *termios_p, speed_t speed) {
    termios_p->c_ispeed = speed;
    return 0;
}
libc_hidden_def(__cfsetispeed)
    versioned_symbol(libc, __cfsetispeed, cfsetispeed, GLIBC_2_42);
#if SHLIB_COMPAT(libc, GLIBC_2_2_5, GLIBC_2_42)
compat_symbol(libc, __cfsetispeed, cfsetispeed, GLIBC_2_2_5);
#endif
