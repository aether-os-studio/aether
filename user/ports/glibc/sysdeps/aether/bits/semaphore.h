/* The layout of `sem_t` on Aether.

   Nothing about a semaphore's representation is the kernel's: it is a value a
   program shares with other programs, and the size and the alignment are the
   whole of what the standard fixes about it. The layout below is the one glibc
   uses on every 64-bit system it has a port for, and it is the one to use here
   -- a semaphore is written by one program and read by another, and two
   binutils-built binaries that disagree about how many bytes it is do not
   disagree loudly. */

#ifndef _SEMAPHORE_H
#error "Never use <bits/semaphore.h> directly; include <semaphore.h> instead."
#endif

#define __SIZEOF_SEM_T 32

/* Value returned if `sem_open' failed.  */
#define SEM_FAILED ((sem_t *)0)

typedef union {
    char __size[__SIZEOF_SEM_T];
    long int __align;
} sem_t;
