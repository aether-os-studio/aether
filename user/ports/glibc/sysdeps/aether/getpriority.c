#include <sys/resource.h>

#include "aether-posix.h"

int __getpriority(enum __priority_which which, id_t who) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation =
                                               AETHER_POSIX_GETPRIORITY,
                                           .arguments = {(uint64_t)which, who}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? (int)(int64_t)control.arguments[0]
                      : __aether_finish(error);
}

libc_hidden_def(__getpriority) weak_alias(__getpriority, getpriority)
