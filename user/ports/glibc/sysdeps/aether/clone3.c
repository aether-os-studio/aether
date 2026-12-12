#include <errno.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <clone_internal.h>

#include "aether-posix.h"

int __aether_clone_args(struct clone_args *args, const void *input,
                        size_t size) {
    if (size > AETHER_POSIX_CLONE_ARGS_MAX_SIZE)
        return E2BIG;
    if (size < AETHER_POSIX_CLONE_ARGS_MIN_SIZE)
        return EINVAL;
    if (input == NULL)
        return EFAULT;
    const unsigned char *bytes = input;
    for (size_t at = sizeof(*args); at < size; ++at)
        if (bytes[at] != 0)
            return E2BIG;
    memset(args, 0, sizeof(*args));
    memcpy(args, input, size < sizeof(*args) ? size : sizeof(*args));
    if (args->exit_signal > 64 ||
        ((args->stack == 0) != (args->stack_size == 0)) ||
        args->stack_size > UINT64_MAX - args->stack)
        return EINVAL;
    if ((args->flags & CLONE_PIDFD) != 0 && args->pidfd == 0)
        return EFAULT;
    return 0;
}

int __clone3(struct clone_args *input, size_t size, int (*function)(void *),
             void *argument) {
    if (input == NULL || function == NULL)
        return __aether_finish(EINVAL);
    struct clone_args args;
    int error = __aether_clone_args(&args, input, size);
    if (error != 0)
        return __aether_finish(error);
    /* The vfork callback uses a COW address space so it can reconnect
       libc's per-process IPC and TLS. The caller waits for exec or exit. */
    if ((args.flags & (CLONE_VM | CLONE_VFORK | CLONE_THREAD)) ==
        (CLONE_VM | CLONE_VFORK))
        args.flags &= ~((uint64_t)CLONE_VM | (uint64_t)CLONE_SETTLS);
    if ((args.flags & CLONE_VM) != 0)
        return __aether_clone_thread(&args, function, argument);
    return __aether_clone_callback(&args, function, argument);
}
libc_hidden_def(__clone3);

/* Raw syscall callers resume on the copied calling stack. A new stack needs
   an assembly continuation supplied by the caller; the C syscall shim
   cannot return through such a frame, so it refuses that form. */
long __aether_clone3(const void *input, size_t size) {
    struct clone_args args;
    int error = __aether_clone_args(&args, input, size);
    if (error != 0)
        return __aether_finish(error);
    if (args.stack != 0 || (args.flags & CLONE_VM) != 0)
        return __aether_finish(ENOSYS);
    return __aether_arch_clone(&args);
}
