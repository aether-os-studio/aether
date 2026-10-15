#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <aether/syscall.h>
#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-linux-syscall.h"

long __aether_linux_machine_syscall(long number, va_list *arguments) {
    if (number != SYS_arch_prctl)
        return __aether_finish(ENOSYS);
    int code = (int)va_arg(*arguments, long);
    uint64_t pointer = va_arg(*arguments, unsigned long);
    uint32_t operation;
    switch (code) {
    case 0x1001:
        operation = AETHER_THREAD_WRITE_AUX;
        break;
    case 0x1002:
        operation = AETHER_THREAD_WRITE_TLS;
        break;
    case 0x1003:
        operation = AETHER_THREAD_READ_TLS;
        break;
    case 0x1004:
        operation = AETHER_THREAD_READ_AUX;
        break;
    default:
        return __aether_finish(EINVAL);
    }
    bool writing = (operation & 1) != 0;
    if (!writing && pointer == 0)
        return __aether_finish(EFAULT);
    int64_t value = aether_thread_pointer(operation, writing ? pointer : 0);
    if (value < 0)
        return __aether_finish(__aether_errno((int)value));
    if (!writing)
        *(uint64_t *)(uintptr_t)pointer = (uint64_t)value;
    return 0;
}
