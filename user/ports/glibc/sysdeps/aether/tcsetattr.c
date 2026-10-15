/* `tcsetattr`: the same block, the other way, with the action the call names.

   glibc's `termios/tcsetattr.c` is a stub, and its invalid-action check and
   "Strychnine checking" speed test are what this keeps. The speed test is kept
   although the speeds are not: a caller that passes a speed this port cannot
   describe is a caller whose `struct termios` this port cannot read, and
   finding that out from an EINVAL is the same answer glibc's own file gives
   for the same input.

   The `TCSANOW`/`TCSADRAIN`/`TCSAFLUSH` three become the three actions the
   wire has. They are not the same numbers: the C library numbers them 0, 1 and
   2 and the wire numbers them 2, 3 and 4, and the mapping is a switch rather
   than an offset because an offset is a thing that drifts.

   Copyright (C) 1991-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2.1 of the License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; if not, see
   <https://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <stddef.h>
#include <termios.h>

#include <aether/terminal.h>

#include "aether-terminal.h"

static int bad_speed(speed_t speed);

/* Set the state of FD to *TERMIOS_P.  */
int __tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }
    if (termios_p == NULL) {
        __set_errno(EINVAL);
        return -1;
    }

    uint32_t action;
    switch (optional_actions) {
    case TCSANOW:
        action = AETHER_TERMINAL_SET_NOW;
        break;
    case TCSADRAIN:
        action = AETHER_TERMINAL_SET_DRAIN;
        break;
    case TCSAFLUSH:
        action = AETHER_TERMINAL_SET_FLUSH;
        break;
    default:
        __set_errno(EINVAL);
        return -1;
    }

    if (bad_speed(termios_p->__ospeed) ||
        bad_speed(termios_p->__ispeed == 0 ? termios_p->__ospeed
                                           : termios_p->__ispeed)) {
        __set_errno(EINVAL);
        return -1;
    }

    struct aether_terminal block;
    int error = __aether_terminal_to_block(termios_p, action, &block);
    if (error == 0)
        error = __aether_terminal_block(fd, &block);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return 0;
}
libc_hidden_def(__tcsetattr) weak_alias(__tcsetattr, tcsetattr)

    /* Strychnine checking.  */
    static int bad_speed(speed_t speed) {
    switch (speed) {
    case B0:
    case B50:
    case B75:
    case B110:
    case B134:
    case B150:
    case B200:
    case B300:
    case B600:
    case B1200:
    case B1800:
    case B2400:
    case B4800:
    case B9600:
    case B19200:
    case B38400:
    case B57600:
    case B115200:
    case B230400:
    case B460800:
    case B500000:
    case B576000:
    case B921600:
    case B1000000:
    case B1152000:
    case B1500000:
    case B2000000:
    case B2500000:
    case B3000000:
    case B3500000:
    case B4000000:
        return 0;
    default:
        return 1;
    }
}
