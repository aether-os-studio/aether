#ifndef _BITS_SIGCONTEXT_H
#define _BITS_SIGCONTEXT_H 1

#if !defined _SIGNAL_H && !defined _SYS_UCONTEXT_H
#error "Include <signal.h> instead of <bits/sigcontext.h>."
#endif

#include <sys/ucontext.h>

struct sigcontext {
    __riscv_mc_gp_state gregs;
    union __riscv_mc_fp_state fpregs;
};

#endif
