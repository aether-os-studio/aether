#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include "clone3.h"
#include "aether-linux-syscall.h"

void __aether_linux_clone_args(unsigned long flags, va_list *arguments,
                               struct clone_args *args) {
    if ((flags & (CLONE_PARENT_SETTID | CLONE_PIDFD | CLONE_CHILD_SETTID |
                  CLONE_CHILD_CLEARTID | CLONE_SETTLS)) != 0) {
        uintptr_t parent = (uintptr_t)va_arg(*arguments, void *);
        args->parent_tid = parent;
        if ((flags & CLONE_PIDFD) != 0)
            args->pidfd = parent;
        /* Linux x86_64 raw clone orders child_tid before TLS. */
        if ((flags &
             (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | CLONE_SETTLS)) != 0) {
            args->child_tid = (uintptr_t)va_arg(*arguments, void *);
            if ((flags & CLONE_SETTLS) != 0)
                args->tls = (uintptr_t)va_arg(*arguments, void *);
        }
    }
}
