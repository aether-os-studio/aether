/* What `<sys/shm.h>` is inside the library.

   glibc's own `include/sys/shm.h` is one line -- `#include_next <sys/shm.h>` --
   and on Linux the file that answers it is the one copied here,
   `sysdeps/unix/sysv/linux/include/sys/shm.h`. It does two things: it brings
   in the declarations every program gets (`sysvipc/sys/shm.h`, which is
   installed as `<sys/shm.h>`), and it adds the internal name `__shmctl64` for a
   library built with 64-bit time.

   Nothing on this system changed the second part. What made the file
   necessary here is the first: a directory called `unix/sysv/linux` is not on
   this port's search path, so the include reached the end of the path and
   stopped at `'sys/shm.h' file not found`. The one consumer was
   `locale/programs/locarchive.c`, which includes it and calls nothing from it
   -- `shmget`, `shmat`, `shmctl` and `shmdt` do not appear in that file once.

   That the header declares an interface this system does not have is not the
   usual kind of lie, and the reason is worth stating: every entry point behind
   it is already the library's `ENOSYS` stub. `sysvipc/shmget.c` and its eleven
   neighbours are glibc's generic files -- `__set_errno (ENOSYS); return -1;` --
   because the Linux versions of them live in `sysdeps/unix/sysv/linux`, which
   this port does not have. So a program that includes this header and calls
   `shmget` is told the operation is not there, which is exactly the answer the
   port gives everywhere else it has no server: see the `sched_*` and
   `rt_sigprocmask` refusals in `sysdep.h` and `lowlevel.c`. Nothing is
   advertised here that is not refused when it is reached. */

#include <sysvipc/sys/shm.h>

#ifndef _ISOMAC

/* There is one time width on this system, so `shmctl64` is `shmctl` -- the
   same substitution glibc makes for any port that has `__TIMESIZE == 64`. */
#if __TIMESIZE == 64
#define __shmctl64 __shmctl
#else
extern int __shmctl64(int shmid, int cmd, struct __shmid64_ds *buf);
libc_hidden_proto(__shmctl64);
#endif

#endif /* _ISOMAC  */
