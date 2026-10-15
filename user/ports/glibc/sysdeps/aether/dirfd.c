/* `dirfd`, which is a field read.

   The descriptor a directory stream was opened on is in the stream itself, so
   there is nothing to ask the system. Upstream's Linux file is this and only
   this; the generic `dirent/dirfd.c` is a stub, and the `#undef` before the
   definition is glibc's, for the public header that turns `dirfd` into a macro
   over the same field.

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

#undef dirfd

int __dirfd(DIR *dirp) { return dirp->fd; }

static_weak_alias(__dirfd, dirfd) libc_hidden_def(dirfd);
