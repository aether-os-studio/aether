#ifndef _BITS_SIGCONTEXT_H
#define _BITS_SIGCONTEXT_H 1

#if !defined _SIGNAL_H && !defined _SYS_UCONTEXT_H
#error "Include <signal.h> instead of <bits/sigcontext.h>."
#endif

/* The kernel's layout, which sys/ucontext.h's mcontext_t mirrors. */
#include <asm/sigcontext.h>

#endif
