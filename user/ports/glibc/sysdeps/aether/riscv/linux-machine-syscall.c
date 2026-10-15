#include <errno.h>
#include <sys/cachectl.h>
#include <sys/hwprobe.h>
#include <sys/syscall.h>
#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-linux-syscall.h"

long __aether_linux_machine_syscall(long number, va_list *arguments) {
    switch (number) {
    case SYS_riscv_flush_icache: {
        void *start = va_arg(*arguments, void *);
        void *end = va_arg(*arguments, void *);
        unsigned long flags = va_arg(*arguments, unsigned long);
        return __riscv_flush_icache(start, end, flags);
    }
    case SYS_riscv_hwprobe: {
        struct riscv_hwprobe *pairs = va_arg(*arguments, void *);
        size_t count = va_arg(*arguments, unsigned long);
        size_t size = va_arg(*arguments, unsigned long);
        unsigned long *cpus = va_arg(*arguments, void *);
        unsigned int flags = (unsigned int)va_arg(*arguments, unsigned long);
        return __aether_finish(
            __riscv_hwprobe(pairs, count, size, cpus, flags));
    }
    default:
        return __aether_finish(ENOSYS);
    }
}
