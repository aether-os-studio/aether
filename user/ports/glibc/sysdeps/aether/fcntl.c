/* The half of `fcntl` this machine does not need.

   glibc keeps `fcntl` and `fcntl64` apart for machines whose offsets are 32
   bits, where the two take differently-shaped `struct flock` arguments and the
   32-bit one has to convert. On this machine `__OFF_T_MATCHES_OFF64_T` holds,
   so upstream's `fcntl.c` compiles to nothing and every name -- `__fcntl`
   among them -- is an alias defined in `fcntl64.c`, which cannot be defined
   from here: an alias has to be declared in the translation unit the function
   is defined in.

   The file is here so that the generic `io/fcntl.c` is not compiled. That one
   is a stub, and it defines `__fcntl` as a *strong* symbol; the alias in
   `fcntl64.c` is weak, so the stub would win every internal call -- `dup`,
   `fdopendir` and the rest -- and answer `ENOSYS`.

   Copyright (C) 2000-2026 Free Software Foundation, Inc.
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

#ifndef __OFF_T_MATCHES_OFF64_T
#error                                                                         \
    "fcntl.c is empty only where fcntl64.c carries every name; this machine is not one of those."
#endif
