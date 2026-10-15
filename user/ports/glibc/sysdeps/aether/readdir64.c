/* `readdir64`, which on this system is `readdir` under another name.

   The two are separate functions in glibc's source only because a system whose
   inode numbers fit in 32 bits has two entry layouts to keep apart. Here
   `__INO_T_MATCHES_INO64_T` holds, so `_DIRENT_MATCHES_DIRENT64` is set, the
   two structures are one structure, and there is nothing to convert. That is
   not a simplification the port made: glibc's own Linux port compiles to the
   same aliases, which is why the reader itself is in `readdir.c` and this file
   is a cast.

   The file exists because `dirent/readdir64.c` is a stub that sets `errno` and
   returns, and because a program that calls `readdir64` on an ordinary
   directory -- which is every program built with `_FILE_OFFSET_BITS=64` --
   would otherwise get that stub.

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

#include <dirent.h>

#include <dirstream.h>

/* Read a directory entry from DIRP.  */
struct dirent64 *__readdir64(DIR *dirp) {
    return (struct dirent64 *)__readdir(dirp);
}
libc_hidden_def(__readdir64) weak_alias(__readdir64, readdir64);
