#include <errno.h>
#include <sys/resource.h>

#include "aether-posix.h"

extern int __aether_getrlimit(enum __rlimit_resource resource,
                              struct rlimit *limits) attribute_hidden;

int __getrlimit64(enum __rlimit_resource resource, struct rlimit64 *limits) {
    if (limits == NULL)
        return __aether_finish(EFAULT);
    struct rlimit value;
    if (__aether_getrlimit(resource, &value) != 0)
        return -1;
    const struct rlimit64 wide = {
        .rlim_cur =
            value.rlim_cur == RLIM_INFINITY ? RLIM64_INFINITY : value.rlim_cur,
        .rlim_max =
            value.rlim_max == RLIM_INFINITY ? RLIM64_INFINITY : value.rlim_max,
    };
    return __aether_finish(__aether_copy_out(limits, &wide, sizeof(wide)));
}

libc_hidden_def(__getrlimit64) weak_alias(__getrlimit64, getrlimit64)
    libc_hidden_weak(getrlimit64)
