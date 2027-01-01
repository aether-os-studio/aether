// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#ifndef AETHER_JDWP_PROCESS_H
#define AETHER_JDWP_PROCESS_H

#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/lock.h>

#define MUTEX_T struct ulock
#define MUTEX_INIT ULOCK_INITIALIZER
#define MUTEX_LOCK(lock) ulock_lock(&(lock))
#define MUTEX_UNLOCK(lock) ulock_unlock(&(lock))
#define THREAD_T uint64_t
#define PID_T uint64_t

static inline uint64_t GET_THREAD_ID(void) {
    struct aether_thread_info info;
    return aether_thread_info(AETHER_CURRENT_THREAD, &info) ? 0
                                                            : info.identifier;
}

static inline uint64_t GETPID(void) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    struct aether_program_info info;
    return boot && aether_program_info(boot->self, &info) == AETHER_OK
               ? info.identifier
               : 0;
}

#define GETMILLSECS(result)                                                    \
    ((result) =                                                                \
         (unsigned)((aether_clock(AETHER_CLOCK_REALTIME) / 1000000) % 1000))

static inline void jdwp_aether_sleep(unsigned seconds) {
    uint32_t word = 0;
    uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        (uint64_t)seconds * 1000000000;
    while (aether_futex_wait(&word, 0, deadline) == AETHER_INTERRUPTED) {
    }
}

#endif
