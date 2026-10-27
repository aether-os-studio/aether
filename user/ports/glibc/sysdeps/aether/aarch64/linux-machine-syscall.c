#include <errno.h>
#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-linux-syscall.h"

/* arm64 has no machine-specific system calls of its own. */
long __aether_linux_machine_syscall(long number, va_list *arguments) {
    (void)number;
    (void)arguments;
    return __aether_finish(ENOSYS);
}
