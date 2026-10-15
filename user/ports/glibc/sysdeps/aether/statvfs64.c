/* `statvfs64`, which is `statvfs` under the other name.

   The two structures have the same shape on this system -- every count is
   already 64 bits wide -- so there is nothing to widen and nothing to copy,
   and the cast is the whole of the difference between the two names. The
   plain call has no prototype for internal callers, so it is declared here,
   beside the one file that makes it.

   Copyright (C) 1998-2026 Free Software Foundation, Inc.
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

#include <sys/statvfs.h>

extern int __statvfs(const char *file, struct statvfs *buf);

int __statvfs64(const char *file, struct statvfs64 *buf) {
    return __statvfs(file, (struct statvfs *)buf);
}

weak_alias(__statvfs64, statvfs64)
