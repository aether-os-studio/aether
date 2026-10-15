/* `readdir64_r`, which is `readdir_r` under another name.

   One structure here, and one function: see `readdir64.c`. The call below is
   the whole of it, and the casts are the two pointers into that one structure
   being spelled the way the two names spell them.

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

/* Read a directory entry from DIRP.  */
int __readdir64_r(DIR *dirp, struct dirent64 *entry, struct dirent64 **result) {
    return __readdir_r(dirp, (struct dirent *)entry, (struct dirent **)result);
}
weak_alias(__readdir64_r, readdir64_r)
