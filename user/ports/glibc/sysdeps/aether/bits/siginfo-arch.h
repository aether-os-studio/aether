/* Adjustments `siginfo_t` needs on this machine, which are none.

   The file exists because Linux's `bits/siginfo-consts.h` includes it: on
   x86_64 the layout the kernel writes and the layout the C library declares
   already agree, and the only architecture that adjusts anything here is x32,
   where `si_utime` has to be aligned to four bytes. */

#ifndef _BITS_SIGINFO_ARCH_H
#define _BITS_SIGINFO_ARCH_H 1

#endif
