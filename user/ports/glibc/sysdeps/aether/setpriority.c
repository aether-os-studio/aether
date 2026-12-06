#include <sys/resource.h>

#include "aether-posix.h"

int __setpriority(enum __priority_which which, id_t who, int priority) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SETPRIORITY,
        .arguments = {(uint64_t)which, who, (uint64_t)(int64_t)priority}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}

libc_hidden_def(__setpriority) weak_alias(__setpriority, setpriority)
