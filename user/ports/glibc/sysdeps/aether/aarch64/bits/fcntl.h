/* The `O_*`, `F_*` and `FD_*` values, and `struct flock`, for a Linux ABI.

   These are Linux's, and copying them is a correction rather than a
   convenience: without this file the port falls back to glibc's generic
   header, whose `O_CREAT`, `O_EXCL` and `O_TRUNC` are the BSD ones and whose
   `AT_*` names do not exist at all. A program on this system passes those
   bits to a system call -- here a request to the posix server -- so a bit
   that means "create" to the program and "exclusive" to the server is a
   program that opens the wrong file. `bits/fcntl-linux.h` is where the bulk
   of it lives, and the three it includes are here beside it. */

/* O_*, F_*, FD_* bit values for the generic Linux ABI.
   Copyright (C) 2011-2026 Free Software Foundation, Inc.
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
   License along with the GNU C Library.  If not, see
   <https://www.gnu.org/licenses/>.  */

#ifndef _FCNTL_H
#error "Never use <bits/fcntl.h> directly; include <fcntl.h> instead."
#endif

#include <bits/wordsize.h>

/* arm64 numbers these differently from x86; ALARM binaries use these. */
#define __O_DIRECTORY 040000
#define __O_NOFOLLOW 0100000
#define __O_DIRECT 0200000

#if __WORDSIZE == 64
#define __O_LARGEFILE 0
/* Linux uses the same record-lock commands for both offset types on 64-bit
   targets. The generic header's 12..14 values are the 32-bit ABI. */
#define F_GETLK64 5
#define F_SETLK64 6
#define F_SETLKW64 7
#endif

struct flock {
    short int l_type;   /* Type of lock: F_RDLCK, F_WRLCK, or F_UNLCK.	*/
    short int l_whence; /* Where `l_start' is relative to (like `lseek').  */
#ifndef __USE_FILE_OFFSET64
    __off_t l_start; /* Offset where the lock begins.  */
    __off_t l_len;   /* Size of the locked area; zero means until EOF.  */
#else
    __off64_t l_start; /* Offset where the lock begins.  */
    __off64_t l_len;   /* Size of the locked area; zero means until EOF.  */
#endif
    __pid_t l_pid; /* Process holding the lock.  */
};

#ifdef __USE_LARGEFILE64
struct flock64 {
    short int l_type;   /* Type of lock: F_RDLCK, F_WRLCK, or F_UNLCK.	*/
    short int l_whence; /* Where `l_start' is relative to (like `lseek').  */
    __off64_t l_start;  /* Offset where the lock begins.  */
    __off64_t l_len;    /* Size of the locked area; zero means until EOF.  */
    __pid_t l_pid;      /* Process holding the lock.  */
};
#endif

/* Include generic Linux declarations.  */
#include <bits/fcntl-linux.h>
