#ifndef _AETHER_TLS_H
#define _AETHER_TLS_H 1

/* TPIDR_EL0 is writable at EL0 and the kernel saves it on every entry, so
   the machine's own TLS_INIT_TP is already right here. */
#include <sysdeps/aarch64/nptl/tls.h>

#ifndef __ASSEMBLER__
#include <aether/syscall.h>
#endif

#endif
