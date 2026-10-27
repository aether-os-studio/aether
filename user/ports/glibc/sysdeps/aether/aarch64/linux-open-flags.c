#include "aether-linux-syscall.h"

/* arm64 puts the wire O_LARGEFILE at 0400000; 0100000 is O_NOFOLLOW here. */
int __aether_linux_open_flags(int flags) { return flags & ~0400000; }
