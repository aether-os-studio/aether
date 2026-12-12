#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <linux/seccomp.h>
#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"

int __aether_linux_seccomp(unsigned int operation, unsigned int flags,
                           const void *argument) {
    int result = (int)aether_call6(AETHER_SYS_SECCOMP, operation, flags,
                                   (uintptr_t)argument, 0, 0, 0);
    return result == AETHER_OK ? 0 : __aether_finish(__aether_errno(result));
}

int __aether_prctl(int option, unsigned long second, unsigned long third,
                   unsigned long fourth, unsigned long fifth) {
    if (option == PR_GET_SECCOMP) {
        int mode = 0;
        int result = __aether_linux_seccomp(AETHER_SECCOMP_GET_MODE, 0, &mode);
        return result == 0 ? mode : result;
    }
    if (option == PR_SET_SECCOMP) {
        if (second != SECCOMP_MODE_FILTER)
            return __aether_finish(EINVAL);
        return __aether_linux_seccomp(AETHER_SECCOMP_INSTALL, 0,
                                      (const void *)(uintptr_t)third);
    }
    if (option == PR_SET_NO_NEW_PRIVS) {
        if (second != 1)
            return __aether_finish(EINVAL);
        int result =
            __aether_linux_seccomp(AETHER_SECCOMP_SET_NO_NEW_PRIVS, 0, NULL);
        if (result != 0)
            return result;
    }
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_PRCTL,
        .arguments = {(uint64_t)option, second, third, fourth, fifth}};
    if (option == PR_SET_PDEATHSIG) {
        control.operation = AETHER_POSIX_DEATH_SIGNAL;
        control.arguments[0] = second;
        control.arguments[1] = 0;
        control.arguments[2] = 0;
        control.arguments[3] = 0;
        control.arguments[4] = 0;
    }
    bool pointer =
        option == PR_GET_PDEATHSIG || option == PR_GET_CHILD_SUBREAPER;
    if (pointer) {
        if (second == 0)
            return __aether_finish(EFAULT);
        control.arguments[1] = 0;
    }
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    if (pointer) {
        *(int *)(uintptr_t)second = (int)control.arguments[0];
        return 0;
    }
    return option == PR_SET_PDEATHSIG ? 0 : (int)control.arguments[0];
}

int __prctl(int option, ...) {
    unsigned long second = 0;
    unsigned long third = 0;
    va_list arguments;
    va_start(arguments, option);
    switch (option) {
    case PR_GET_DUMPABLE:
    case PR_GET_KEEPCAPS:
    case PR_GET_SECUREBITS:
    case PR_GET_NO_NEW_PRIVS:
    case PR_GET_SECCOMP:
        break;
    case PR_SET_PDEATHSIG:
    case PR_SET_DUMPABLE:
    case PR_GET_PDEATHSIG:
    case PR_GET_CHILD_SUBREAPER:
    case PR_SET_KEEPCAPS:
    case PR_CAPBSET_READ:
    case PR_CAPBSET_DROP:
    case PR_SET_SECUREBITS:
    case PR_SET_NO_NEW_PRIVS:
        second = va_arg(arguments, unsigned long);
        break;
    case PR_SET_SECCOMP:
        second = va_arg(arguments, unsigned long);
        third = va_arg(arguments, unsigned long);
        break;
    case PR_CAP_AMBIENT:
        second = va_arg(arguments, unsigned long);
        if (second != PR_CAP_AMBIENT_CLEAR_ALL)
            third = va_arg(arguments, unsigned long);
        break;
    default:
        va_end(arguments);
        return __aether_finish(EINVAL);
    }
    va_end(arguments);
    return __aether_prctl(option, second, third, 0, 0);
}
libc_hidden_def(__prctl) weak_alias(__prctl, prctl);
