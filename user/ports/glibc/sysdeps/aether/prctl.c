#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/prctl.h>

#include "aether-posix.h"

int __aether_prctl(int option, unsigned long second, unsigned long third,
                   unsigned long fourth, unsigned long fifth) {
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
    case PR_GET_KEEPCAPS:
    case PR_GET_SECUREBITS:
    case PR_GET_NO_NEW_PRIVS:
        break;
    case PR_SET_PDEATHSIG:
    case PR_GET_PDEATHSIG:
    case PR_GET_CHILD_SUBREAPER:
    case PR_SET_KEEPCAPS:
    case PR_CAPBSET_READ:
    case PR_CAPBSET_DROP:
    case PR_SET_SECUREBITS:
    case PR_SET_NO_NEW_PRIVS:
        second = va_arg(arguments, unsigned long);
        break;
    case PR_CAP_AMBIENT:
        second = va_arg(arguments, unsigned long);
        if (second != PR_CAP_AMBIENT_CLEAR_ALL)
            third = va_arg(arguments, unsigned long);
        break;
    default:
        va_end(arguments);
        return __aether_finish(ENOSYS);
    }
    va_end(arguments);
    return __aether_prctl(option, second, third, 0, 0);
}
libc_hidden_def(__prctl) weak_alias(__prctl, prctl);
