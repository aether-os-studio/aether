#include "aether-linux-syscall.h"

/* The generic 64-bit Linux ABI accepts the wire O_LARGEFILE bit even when
   libc exposes O_LARGEFILE as zero. Offsets here are already 64 bits. */
int __aether_linux_open_flags(int flags) { return flags & ~0100000; }
