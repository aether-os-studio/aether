/* `rmdir`, which is `unlinkat` with the flag that says the name is a
   directory's.

   What removes a directory is the same request that removes a file, and the
   server asks the mount table before it does either: a mount point is not an
   entry of the filesystem below it, so removing the name would leave the mount
   unreachable rather than gone.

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

/* Remove the directory PATH.  */
int __rmdir(const char *path) { return unlinkat(AT_FDCWD, path, AT_REMOVEDIR); }
weak_alias(__rmdir, rmdir)
