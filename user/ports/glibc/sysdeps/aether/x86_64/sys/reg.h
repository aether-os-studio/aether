/* Where a register lives in the block `ptrace` hands back.

   The numbers are Linux's for this machine and are taken whole. Nothing here
   reads them: this system has no `ptrace`, and the file is reached only by
   `nptl_db/db_info.c`, which is built into the thread-debug helper and asks
   for `<sys/reg.h>` to name the register that holds the thread descriptor.
   The names and their order are the architecture's rather than a kernel's --
   they are the order the processor's own `struct user` uses -- which is why
   they travel with a port instead of being left behind with the rest of
   Linux. */

/* Copyright (C) 2001-2026 Free Software Foundation, Inc.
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

#ifndef _SYS_REG_H
#define _SYS_REG_H 1

/* Index into an array of 8 byte longs returned from ptrace for
   location of the users' stored general purpose registers.  */

#define R15 0
#define R14 1
#define R13 2
#define R12 3
#define RBP 4
#define RBX 5
#define R11 6
#define R10 7
#define R9 8
#define R8 9
#define RAX 10
#define RCX 11
#define RDX 12
#define RSI 13
#define RDI 14
#define ORIG_RAX 15
#define RIP 16
#define CS 17
#define EFLAGS 18
#define RSP 19
#define SS 20
#define FS_BASE 21
#define GS_BASE 22
#define DS 23
#define ES 24
#define FS 25
#define GS 26

#endif
