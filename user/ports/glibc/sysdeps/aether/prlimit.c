/* `prlimit` and `prlimit64`, for the process that is asking.

   `prlimit` is `getrlimit` and `setrlimit` addressed at a *process*: one call
   that reads a limit and changes it, and that may name a process other than
   the caller's. The server holds a limit per process and has the two requests
   these two calls are already built on -- `AETHER_POSIX_GETRLIMIT` and
   `SETRLIMIT`, which are `getrlimit.c` and `setrlimit.c` beside this file,
   and both about the caller. What it has no operation for is a *second*
   process's limits, so a pid that is not this process's answers `ENOSYS`
   rather than a guess: the name this call is given is what a caller uses to
   reach a privilege it does not have, and inventing an answer would be the
   one failure worse than refusing.

   For this process the pair is read and then written rather than one atomic
   step, because the server's SETRLIMIT does not report what it replaced: a
   caller that asks for both the old limits and a change gets the state as it
   was a request earlier. That is the one difference from Linux's call, and a
   single process with no other thread changing its own limits cannot tell.

   Both names are here because both are declared: `bits/resource.h` has
   `prlimit`, and redirects it to `prlimit64` under `_FILE_OFFSET_BITS=64`. */

#include <errno.h>
#include <sys/resource.h>
#include <unistd.h>

/* The two limits as the two words the server keeps them in. `have_new` says
   the caller asked for a change and `want_old` that it asked what was there;
   the answers come back the same way. */
static int prlimit_words(__pid_t pid, enum __rlimit_resource resource,
                         int have_new, uint64_t set_cur, uint64_t set_max,
                         int want_old, uint64_t *old_cur, uint64_t *old_max) {
    if (pid != 0 && pid != __getpid())
        return ENOSYS;

    if (want_old) {
        struct rlimit limits;
        if (__getrlimit(resource, &limits) < 0)
            return errno;
        *old_cur = (uint64_t)limits.rlim_cur;
        *old_max = (uint64_t)limits.rlim_max;
    }
    if (have_new) {
        struct rlimit limits = {.rlim_cur = (rlim_t)set_cur,
                                .rlim_max = (rlim_t)set_max};
        if (__setrlimit(resource, &limits) < 0)
            return errno;
    }
    return 0;
}

int __prlimit64(__pid_t pid, enum __rlimit_resource resource,
                const struct rlimit64 *new_limit, struct rlimit64 *old_limit) {
    uint64_t old_cur = 0;
    uint64_t old_max = 0;
    int error =
        prlimit_words(pid, resource, new_limit != NULL,
                      new_limit != NULL ? (uint64_t)new_limit->rlim_cur : 0,
                      new_limit != NULL ? (uint64_t)new_limit->rlim_max : 0,
                      old_limit != NULL, &old_cur, &old_max);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    if (old_limit != NULL) {
        old_limit->rlim_cur = (rlim64_t)old_cur;
        old_limit->rlim_max = (rlim64_t)old_max;
    }
    return 0;
}
libc_hidden_def(__prlimit64) weak_alias(__prlimit64, prlimit64);

int __prlimit(__pid_t pid, enum __rlimit_resource resource,
              const struct rlimit *new_limit, struct rlimit *old_limit) {
    uint64_t old_cur = 0;
    uint64_t old_max = 0;
    int error =
        prlimit_words(pid, resource, new_limit != NULL,
                      new_limit != NULL ? (uint64_t)new_limit->rlim_cur : 0,
                      new_limit != NULL ? (uint64_t)new_limit->rlim_max : 0,
                      old_limit != NULL, &old_cur, &old_max);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    if (old_limit != NULL) {
        old_limit->rlim_cur = (rlim_t)old_cur;
        old_limit->rlim_max = (rlim_t)old_max;
    }
    return 0;
}
libc_hidden_def(__prlimit) weak_alias(__prlimit, prlimit);
