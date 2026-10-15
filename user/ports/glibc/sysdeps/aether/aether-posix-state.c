/* The one connection to the posix server, defined once for the whole process.

   What it is and why it must not be a static in `aether-posix.c` is written
   out in `aether-posix.h`, beside the structure itself. What is here is the
   reason this is a file of its own, which is that a definition has to be in
   exactly one of the two images.

   `sysdep-dl-routines` is the list whose objects go into ld.so and into the
   static library; `elf/Makefile` takes every one of them back out of the
   shared library, in `elide-routines.os`, whose own comment says it in as many
   words -- "they are absent from the shared libc, because that code is in
   ld.so". So this file is the loader's: `libc.so.6` carries a reference to the
   name and nothing that answers it, the loader answers it at start-up, and a
   program with no loader finds the definition in its own `libc.a`. The name is
   exported from the loader by the `ld` node of `Versions`, which is not
   optional -- a generated version script ends with `local: *;`, so a global
   nothing lists is not exported at all.

   Nothing in it needs a constructor: every field is zero, and zero is what
   every field means before the first call. `CONNECTION_CLOSED` is zero, the
   scratch region and the call list are absent, and a program that never calls
   into the C library never touches any of it. */

#include "aether-posix.h"

struct aether_posix_connection __aether_posix_connection;
