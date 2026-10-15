/* Minimum guaranteed maximum values for system limits.

   A `limits.h` macro here is a promise about the smallest value a limit will
   ever take, not the value it has: `sysconf` is what a program is supposed to
   ask. Aether's posix server owns the real numbers -- `AETHER_POSIX_FD_LIMIT`,
   `AETHER_POSIX_NAME_MAX` and `AETHER_POSIX_PATH_MAX` in <aether/posix.h> are
   where it keeps them -- and the ones below are chosen to be true of it.

   Nothing is defined that the server cannot keep. `OPEN_MAX` is the example
   worth naming: Linux deliberately leaves it undefined because a descriptor
   limit that can be changed at run time must not be baked into a compile-time
   macro, and Aether's is a per-program table that `setrlimit` moves. */

#ifndef _BITS_LOCAL_LIM_H
#define _BITS_LOCAL_LIM_H 1

/* The longest path the server will take. It is the server's own number --
   `AETHER_POSIX_PATH_MAX` is what it enforces, and a `PATH_MAX` that disagreed
   with it would be a length a program compiled against and was then refused
   for -- but it is written out here and not taken from the header that states
   it, and this is the one place in this directory that does that. The reason
   is that this file is reached from *inside* `<limits.h>`: glibc's own file
   calls it from `bits/posix1_lim.h`, and `CHAR_BIT` is not defined until near
   `<limits.h>`'s end. Every header under `aether/` reaches `<stdatomic.h>`
   through `<aether/ipc.h>`, and in C++ that name is the C++ standard library's,
   which reaches `<chrono>`, which reaches `ratio`, which uses `CHAR_BIT` --
   undefined, because the header that defines it is the one still being read.
   So including `<aether/posix.h>` here closes a cycle; it stopped libcxx, the
   first C++ program in this tree, and nothing in `aether/` was at fault.
   `<linux/limits.h>`, which is what Linux's file of this name takes, is not
   open either: it carries the *kernel's* numbers and this system's server does
   not agree with all of them (`NGROUPS_MAX` there is 65536; the server's cap
   is 32, `AETHER_POSIX_GROUPS_LIMIT`).

   What keeps the two numbers honest instead of a shared include is an
   assertion: `aether-posix.c` includes this header and `<aether/posix.h>`
   together and holds `PATH_MAX` against `AETHER_POSIX_PATH_MAX` at compile
   time, so a drift this file cannot rule out by construction stops the build
   rather than a program. */
#define PATH_MAX 4096

/* `PIPE_BUF` for the same reason and by the same route: the number is
   `AETHER_RING_ATOMIC_SIZE` in `<aether/ring.h>`, which says why the number is
   Linux's -- a program's expectation is -- and it is written out here because
   that header is reached the same way `<aether/posix.h>` is, and is not
   self-contained besides. The assertion beside the one above holds the two to
   each other. */
#define PIPE_BUF 4096

/* POSIX's floor on open descriptors is 20 and glibc defines that itself.
   What this system will allow is `AETHER_POSIX_FD_LIMIT`, and `sysconf` is
   the call that answers with it. */

/* The bytes a program may spend on its arguments and environment together.
   The server's exec packet is `AETHER_EXEC_MAX_BYTES` (32 KiB) and it carries
   the path and the vector table as well as the strings, so this is below what
   a longest path and a full table of 256 vectors can leave: a floor in the
   same sense as the rest of this file, and not the packet's size.
   It has to be defined for more than `limits.h`: this is the macro the generic
   `sysconf` answers `_SC_ARG_MAX` with, and its other answer is `-1` -- which
   systemd's `sc_arg_max()` asserts on (`assert(l > 0)`), so `systemd-udevd`
   aborts before it classifies a device and no compositor finds input. */
#define ARG_MAX 16384

/* The server's own name limit, which is the smaller of the two that matter:
   `NAME_MAX` is a filename and `AETHER_POSIX_NAME_MAX` is what the filesystem
   will store. The value is 255 rather than 256 because a C string counts the
   terminator the server's count does not. */
#define NAME_MAX 255

/* POSIX requires this one to be defined. A program's supplementary groups are
   a list the server holds, and this is the largest it will answer with. */
#define NGROUPS_MAX 256

/* Thread-specific data keys. The 128 is POSIX's floor; what this
   implementation supports is the same number, because a key table is an array
   in the thread descriptor and there is no reason to make the two differ. */
#define _POSIX_THREAD_KEYS_MAX 128
#define PTHREAD_KEYS_MAX 128

/* The number of times a key's destructor is run before the library gives up
   on it. Four is what POSIX asks for and what NPTL does. */
#define _POSIX_THREAD_DESTRUCTOR_ITERATIONS 4
#define PTHREAD_DESTRUCTOR_ITERATIONS _POSIX_THREAD_DESTRUCTOR_ITERATIONS

/* POSIX's floor on threads per process. Aether's kernel has no fixed limit --
   a program's threads are handles in its handle space -- so the macro that
   would say "at most this many" is deliberately not defined. */
#define _POSIX_THREAD_THREADS_MAX 64
#undef PTHREAD_THREADS_MAX

/* How far a process may lower its asynchronous I/O priority. */
#define AIO_PRIO_DELTA_MAX 20

/* The largest value a semaphore may hold. */
#define SEM_VALUE_MAX (2147483647)

/* The longest a timer may be overrun before it stops counting. */
#define DELAYTIMER_MAX 2147483647

/* Terminal and login name lengths, which are conventions rather than
   limits the kernel enforces. */
#define TTY_NAME_MAX 32
#define LOGIN_NAME_MAX 256
#define HOST_NAME_MAX 64

/* The largest priority a message queue may hold a message at. */
#define MQ_PRIO_MAX 32768

/* This one is a value the library chose, not a limit of the system, and the
   header that defines it is the file next to this one. */
#include <bits/pthread_stack_min-dynamic.h>

#endif /* bits/local_lim.h */
