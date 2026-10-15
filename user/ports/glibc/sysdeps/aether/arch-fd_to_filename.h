/* The path by which an open descriptor can be named.

   `/proc/self/fd/N` is how glibc asks a kernel what a descriptor is attached
   to, and on Aether the question is answered the same way -- the proc
   filesystem is the port's own, and these are the paths it serves, because
   that is what every program in this tree already expects to read. Nothing
   here is a Linux kernel interface; it is a naming convention the port's
   `/proc` implements. */

/* Query filename corresponding to an open FD.  Linux version.
   Copyright (C) 2020-2026 Free Software Foundation, Inc.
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

#define FD_TO_FILENAME_PREFIX "/proc/self/fd/"
