/* The cancellable system call, which is a call this system does not make.

   On a system with numbered calls this is the assembly that issues one and
   carries two labels the cancellation handler looks for; it is how a thread
   parked in a blocking call is told to die. There is no such path here --
   `sysdep.h` turns `INTERNAL_SYSCALL_CANCEL` into the ordinary call, so
   `__internal_syscall_cancel`, this function's only caller, is never entered.

   It exists because `nptl/Makefile` names the file, and it refuses the way the
   rest of the port refuses a number: by handing it to
   `__aether_syscall_number`, so that the one place a number could mean anything
   stays the one place it is refused. A number a caller chose is a number whose
   meaning is Linux's, and there is nothing on this system for it to reach. */

#include <sysdep.h>

#include <pthreadP.h>

long int __syscall_cancel_arch(
    volatile int *cancelhandling, __syscall_arg_t nr, __syscall_arg_t arg1,
    __syscall_arg_t arg2, __syscall_arg_t arg3, __syscall_arg_t arg4,
    __syscall_arg_t arg5, __syscall_arg_t arg6 __SYSCALL_CANCEL7_ARCH_ARG_DEF) {
    (void)cancelhandling;
    return __aether_syscall_number((long int)nr, arg1, arg2, arg3, arg4, arg5,
                                   arg6);
}
