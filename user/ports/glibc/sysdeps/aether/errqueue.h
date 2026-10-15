/* What a socket reports when it is asked to carry its own errors back.

   Taken from glibc's Linux port for the usual reason: the layout is the ABI.
   A program that reads one of these out of a control message reads the bytes
   the side that queued it wrote, and those bytes are Linux's structure.

   The file is here because `bits/in.h` now defines `IP_RECVERR`, which is what
   `res_enable_icmp` needs and what glibc's `sunrpc` guards its error reporting
   on -- so a directory that answered the constant without answering the
   structure left `clnt_udp` naming a type nothing had defined. Whether the
   server behind a descriptor ever queues one of these is the server's business;
   what a program compiles against is this. */

/* Copyright (C) 2000-2026 Free Software Foundation, Inc.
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

/* Linux version.  */

#ifndef _BITS_ERRQUEUE_H
#define _BITS_ERRQUEUE_H 1

#include <sys/types.h>
#include <sys/socket.h>

struct sock_extended_err {
    uint32_t ee_errno;
    uint8_t ee_origin;
    uint8_t ee_type;
    uint8_t ee_code;
    uint8_t ee_pad;
    uint32_t ee_info;
    uint32_t ee_data;
};

#define SO_EE_ORIGIN_NONE 0
#define SO_EE_ORIGIN_LOCAL 1
#define SO_EE_ORIGIN_ICMP 2
#define SO_EE_ORIGIN_ICMP6 3

#define SO_EE_OFFENDER(see)                                                    \
    ((struct sockaddr *)(((struct sock_extended_err)(see)) + 1))

#endif /* bits/errqueue.h */
