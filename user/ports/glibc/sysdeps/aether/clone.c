#include <errno.h>
#include <sched.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>

#include <aether/syscall.h>
#include <clone_internal.h>

#include "aether-posix.h"

struct aether_clone_call {
    struct clone_args args;
    int (*function)(void *);
    void *argument;
};

extern void __aether_process_clone_start(void) attribute_hidden;
void __aether_process_clone_child(aether_handle_t endpoint,
                                  const struct aether_clone_call *call)
    attribute_hidden __attribute__((noreturn));

int __aether_clone_callback(const struct clone_args *args,
                            int (*function)(void *), void *argument) {
    uintptr_t top = (uintptr_t)(args->stack + args->stack_size);
    size_t room = (sizeof(struct aether_clone_call) + 15) & ~(size_t)15;
    if (args->stack == 0 || args->stack_size < room + 16 || top < args->stack ||
        (top & 15) != 0)
        return __aether_finish(EINVAL);
    uintptr_t base = top - room;
    struct aether_clone_call *call = (struct aether_clone_call *)base;
    *call = (struct aether_clone_call){
        .args = *args, .function = function, .argument = argument};
    return __aether_clone_request(
        (void *)(uintptr_t)__aether_process_clone_start, (void *)base, args);
}

void __aether_process_clone_child(aether_handle_t endpoint,
                                  const struct aether_clone_call *call) {
    (void)__aether_clone_child(endpoint, &call->args);
    _exit(call->function(call->argument));
}

int __clone(int (*function)(void *), void *child_stack, int flags,
            void *argument, ...) {
    if (function == NULL || child_stack == NULL)
        return __aether_finish(EINVAL);
    uint64_t options = (uint32_t)flags;
    if ((options & (CLONE_PIDFD | CLONE_PARENT_SETTID)) ==
        (CLONE_PIDFD | CLONE_PARENT_SETTID))
        return __aether_finish(EINVAL);
    struct clone_args args = {.flags = options & ~UINT64_C(0xff),
                              .exit_signal = options & UINT64_C(0xff)};
    /* clone's optional arguments keep their ABI positions, including unused
       placeholders before a requested TLS or child-TID argument. */
    va_list list;
    va_start(list, argument);
    if ((options & (CLONE_PARENT_SETTID | CLONE_PIDFD | CLONE_SETTLS |
                    CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) != 0) {
        uintptr_t parent = (uintptr_t)va_arg(list, void *);
        args.parent_tid = parent;
        if ((options & CLONE_PIDFD) != 0)
            args.pidfd = parent;
        if ((options &
             (CLONE_SETTLS | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) != 0) {
            args.tls = (uintptr_t)va_arg(list, void *);
            if ((options & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) != 0)
                args.child_tid = (uintptr_t)va_arg(list, void *);
        }
    }
    va_end(list);
    uintptr_t top = (uintptr_t)child_stack & ~(uintptr_t)15;
    /* Legacy clone supplies only the top; the trampoline needs this much
       room at the top of the caller's stack allocation. */
    if (top < 256)
        return __aether_finish(EINVAL);
    args.stack = top - 256;
    args.stack_size = 256;
    return __clone3(&args, sizeof(args), function, argument);
}
libc_hidden_def(__clone) weak_alias(__clone, clone)
