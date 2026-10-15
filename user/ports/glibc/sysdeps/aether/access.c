/* `access`, which is the same question `faccessat` answers, asked about the
   working directory and with nothing asked about identity.

   The two flags are clear, which is what says so: no descriptor to resolve
   against and no effective identity to ask about -- there is only one identity
   here, and `faccessat.c` says what the question comes to without it.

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

#include <fcntl.h>
#include <unistd.h>

/* Test for access to FILE.  */
int __access(const char *file, int type) {
    return __faccessat(AT_FDCWD, file, type, 0);
}
libc_hidden_def(__access) weak_alias(__access, access)
