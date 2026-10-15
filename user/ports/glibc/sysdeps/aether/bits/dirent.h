/* Copyright (C) 1996-2026 Free Software Foundation, Inc.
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

/* This file is glibc's Linux one, and it is here because the port does not
   read the directory it lives in -- see `Implies` beside this file. Nothing
   in the port or in `sysdeps/generic` answers this name, so the file that
   did was glibc's top-level `bits/dirent.h`, which is the 4.4BSD layout: it
   has a `d_namlen` and no `d_off`. That is not the layout this system reads.

   `struct dirent` is the C library's own -- the server speaks
   `aether_posix_directory_entry`, which is a different record entirely -- so
   the layout is the port's to choose, and this is the one to choose for two
   reasons.

   The first is that it was already the choice. The library this tree ran on
   before this one declared the same five members, `d_ino`, `d_off`,
   `d_reclen`, `d_type` and `d_name[256]`, and every program in the tree was
   compiled against it. Reaching for the BSD layout in a new port silently
   renumbers nothing -- the fields are named, not positional -- but it takes
   `d_off` away from software that reads it, and it puts `d_namlen` in front
   of software that does not expect a fourth field. systemd asserts the
   layout outright, in `src/basic/dirent-util.h`:

       assert_cc(offsetof(struct dirent, d_off) == offsetof(struct dirent64,
   d_off)); assert_cc(sizeof_field(struct dirent, d_off) == sizeof_field(struct
   dirent64, d_off));

   which fails to compile against the BSD one, and is how this file came to
   be written.

   The second is that `d_off` is the field the port was working around.
   `__aether_read_directory` converts the server's block into these records
   one at a time and the server reports, with each entry, where the next one
   begins -- the position `telldir` answers. With no `d_off` to put it in, the
   port wrote it into a word of its own past the name, at the end of each
   record, and read it back out of there; see the comment on that function.
   The record that carries `d_off` carries that word in the place it belongs,
   and the whole arrangement goes away.

   Nothing names this file: `dirent/Makefile` names `bits/dirent.h` already,
   and a header's contents are resolved through the sysdep search path, which
   puts `sysdeps/aether` first -- the same reason `bits/param.h`,
   `bits/termios.h` and `sys/ttydefaults.h` come from this directory without
   being named. */

#ifndef _DIRENT_H
#error "Never use <bits/dirent.h> directly; include <dirent.h> instead."
#endif

struct dirent {
#ifndef __USE_FILE_OFFSET64
    __ino_t d_ino;
    __off_t d_off;
#else
    __ino64_t d_ino;
    __off64_t d_off;
#endif
    unsigned short int d_reclen;
    unsigned char d_type;
    char d_name[256]; /* We must not include limits.h! */
};

#ifdef __USE_LARGEFILE64
struct dirent64 {
    __ino64_t d_ino;
    __off64_t d_off;
    unsigned short int d_reclen;
    unsigned char d_type;
    char d_name[256]; /* We must not include limits.h! */
};
#endif

#define d_fileno d_ino /* Backwards compatibility.  */

#undef _DIRENT_HAVE_D_NAMLEN
#define _DIRENT_HAVE_D_RECLEN
#define _DIRENT_HAVE_D_OFF
#define _DIRENT_HAVE_D_TYPE

#if defined __OFF_T_MATCHES_OFF64_T && defined __INO_T_MATCHES_INO64_T
/* Inform libc code that these two types are effectively identical.  */
#define _DIRENT_MATCHES_DIRENT64 1
#else
#define _DIRENT_MATCHES_DIRENT64 0
#endif
