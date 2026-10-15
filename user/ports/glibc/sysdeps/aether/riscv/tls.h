#ifndef _AETHER_TLS_H
#define _AETHER_TLS_H 1

#include <sysdeps/riscv/nptl/tls.h>

#ifndef __ASSEMBLER__
#include <aether/syscall.h>

#undef TLS_INIT_TP
#define TLS_INIT_TP(tcbp)                                                      \
    (aether_thread_set_tls((uintptr_t)(tcbp) + TLS_TCB_OFFSET) == 0)
#endif

#endif
