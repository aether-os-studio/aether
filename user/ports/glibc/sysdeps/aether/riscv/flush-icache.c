#include <errno.h>
#include <sys/cachectl.h>
#include <aether/syscall.h>
#include "aether-libc.h"

int __riscv_flush_icache(void *start, void *end, unsigned long flags) {
    (void)start;
    (void)end;
    if ((flags & ~1UL) != 0)
        return __set_errno(EINVAL), -1;
    /* Synchronizing all harts also satisfies the caller-only request. */
    int result = aether_sync_code();
    return result == AETHER_OK ? 0 : (__set_errno(__aether_errno(result)), -1);
}
