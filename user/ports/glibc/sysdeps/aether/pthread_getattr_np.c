/* Copyright (C) 2002-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2.1 of the License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; if not, see
   <https://www.gnu.org/licenses/>.  */

#include <aether/exec.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <shlib-compat.h>
#include <sys/auxv.h>
#include "pthreadP.h"
#include <lowlevellock.h>
#include <ldsodefs.h>

int __pthread_getattr_np(pthread_t thread_id, pthread_attr_t *attr) {
    struct pthread *thread = (struct pthread *)thread_id;

    /* Prepare the new thread attribute.  */
    int ret = __pthread_attr_init(attr);
    if (ret != 0)
        return ret;

    struct pthread_attr *iattr = (struct pthread_attr *)attr;

    lll_lock(thread->lock, LLL_PRIVATE);

    /* The thread library is responsible for keeping the values in the
       thread descriptor up-to-date in case the user changes them.  */
    memcpy(&iattr->schedparam, &thread->schedparam, sizeof(struct sched_param));
    iattr->schedpolicy = thread->schedpolicy;

    /* Clear the flags work.  */
    iattr->flags = thread->flags;

    /* The thread might be detached by now.  */
    if (atomic_load_relaxed(&thread->joinstate) == THREAD_STATE_DETACHED)
        iattr->flags |= ATTR_FLAG_DETACHSTATE;

    /* This is the guardsize after adjusting it.  */
    iattr->guardsize = thread->reported_guardsize;

    /* The sizes are subject to alignment.  */
    if (__glibc_likely(thread->stackblock != NULL)) {
        /* The stack size reported to the user should not include the
       guard size.  */
        iattr->stacksize = thread->stackblock_size - thread->guardsize;
#if _STACK_GROWS_DOWN
        iattr->stackaddr = (char *)thread->stackblock + thread->stackblock_size;
#else
        iattr->stackaddr = (char *)thread->stackblock;
#endif
    } else {
        /* The initial thread has no NPTL stack allocation. Aether maps its
           entire stack at exec time and publishes that extent in auxv; there
           is no Linux /proc/self/maps or automatic stack growth. A later
           RLIMIT_STACK change must not change these mapping bounds. */
        unsigned long int base, size;
        if (!__getauxval2(AETHER_AT_STACK_BASE, &base) ||
            !__getauxval2(AETHER_AT_STACK_SIZE, &size))
            ret = ENOSYS;
        else if (size == 0 || base > UINTPTR_MAX - size ||
                 (uintptr_t)__libc_stack_end < base ||
                 (uintptr_t)__libc_stack_end >= base + size)
            ret = EINVAL;
        else {
#if _STACK_GROWS_DOWN
            iattr->stackaddr = (void *)(base + size);
#else
            iattr->stackaddr = (void *)base;
#endif
            iattr->stacksize = size;
        }
    }

    iattr->flags |= ATTR_FLAG_STACKADDR;

    if (ret == 0) {
        size_t size = 16;
        cpu_set_t *cpuset = NULL;

        do {
            size <<= 1;

            void *newp = realloc(cpuset, size);
            if (newp == NULL) {
                ret = ENOMEM;
                break;
            }
            cpuset = (cpu_set_t *)newp;

            ret = __pthread_getaffinity_np(thread_id, size, cpuset);
        }
        /* Pick some ridiculous upper limit.  Is 8 million CPUs enough?  */
        while (ret == EINVAL && size < 1024 * 1024);

        if (ret == 0)
            ret = __pthread_attr_setaffinity_np(attr, size, cpuset);
        else if (ret == ENOSYS)
            /* There is no such functionality.  */
            ret = 0;
        free(cpuset);
    }

    lll_unlock(thread->lock, LLL_PRIVATE);

    if (ret != 0)
        __pthread_attr_destroy(attr);

    return ret;
}
versioned_symbol(libc, __pthread_getattr_np, pthread_getattr_np, GLIBC_2_32);

#if SHLIB_COMPAT(libc, GLIBC_2_2_3, GLIBC_2_32)
strong_alias(__pthread_getattr_np, __pthread_getattr_np_alias)
    compat_symbol(libc, __pthread_getattr_np_alias, pthread_getattr_np,
                  GLIBC_2_2_3);
#endif
