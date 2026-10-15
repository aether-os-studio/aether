#ifndef _SINGLE_THREAD_H
#define _SINGLE_THREAD_H 1

#if IS_IN(libc) && !defined __ASSEMBLER__
#include <sys/single_threaded.h>
#define SINGLE_THREAD_P (__libc_single_threaded_internal != 0)
#else
#define SINGLE_THREAD_P (0)
#endif

#define RTLD_SINGLE_THREAD_P SINGLE_THREAD_P

#endif
