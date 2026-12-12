/* `getrlimit`, which reads the process view unless its writer is active.

   The two limits travel as the two words a request has for them: the soft one
   is what the process is held to, the hard one is what it may raise that to,
   and the server holds both per process. A resource the system charges for
   nothing is answered with no limit at all -- the largest number the field can
   hold, which is what `RLIM_INFINITY` is. */

#include <errno.h>
#include <stdatomic.h>
#include <sys/resource.h>

#include "aether-posix.h"

int __aether_getrlimit(enum __rlimit_resource resource,
                       struct rlimit *limits) attribute_hidden;
int __aether_getrlimit(enum __rlimit_resource resource, struct rlimit *limits) {
    if ((uint64_t)resource >= AETHER_POSIX_RLIMIT_COUNT)
        return __aether_finish(EINVAL);

    int error = __aether_connect();
    if (error != 0)
        return __aether_finish(error);
    const struct aether_posix_view *view = __aether_view();
    for (unsigned int attempt = 0; attempt < 64; ++attempt) {
        uint64_t sequence =
            atomic_load_explicit(&view->sequence, memory_order_acquire);
        if ((sequence & 1U) != 0)
            continue;
        rlim_t soft = (rlim_t)atomic_load_explicit(&view->rlimit_soft[resource],
                                                   memory_order_relaxed);
        rlim_t hard = (rlim_t)atomic_load_explicit(&view->rlimit_hard[resource],
                                                   memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (sequence ==
            atomic_load_explicit(&view->sequence, memory_order_acquire)) {
            limits->rlim_cur = soft;
            limits->rlim_max = hard;
            return 0;
        }
    }

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETRLIMIT,
                                           .arguments = {(uint64_t)resource}};
    error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);

    limits->rlim_cur = (rlim_t)control.arguments[0];
    limits->rlim_max = (rlim_t)control.arguments[1];
    return 0;
}

int __getrlimit(enum __rlimit_resource resource, struct rlimit *limits) {
    if (limits == NULL)
        return __aether_finish(EFAULT);
    struct rlimit value;
    if (__aether_getrlimit(resource, &value) != 0)
        return -1;
    return __aether_finish(__aether_copy_out(limits, &value, sizeof(value)));
}

libc_hidden_def(__getrlimit) weak_alias(__getrlimit, getrlimit);
