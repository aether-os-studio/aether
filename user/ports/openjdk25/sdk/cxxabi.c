#include <aether/syscall.h>
#include <stdbool.h>
#include <stdlib.h>

// The low byte of the Itanium guard is set once initialization finishes.
enum { GUARD_INITIALIZED = 1, GUARD_RUNNING = 0x100 };

int __cxa_guard_acquire(uint32_t *guard) {
    for (;;) {
        uint32_t state = 0;
        if (__atomic_compare_exchange_n(guard, &state, GUARD_RUNNING, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
            return 1;
        if (state == GUARD_INITIALIZED)
            return 0;
        (void)aether_futex_wait(guard, state, UINT64_MAX);
    }
}

void __cxa_guard_release(uint32_t *guard) {
    __atomic_store_n(guard, GUARD_INITIALIZED, __ATOMIC_RELEASE);
    (void)aether_futex_wake(guard, UINT32_MAX);
}

void __cxa_guard_abort(uint32_t *guard) {
    __atomic_store_n(guard, 0, __ATOMIC_RELEASE);
    (void)aether_futex_wake(guard, UINT32_MAX);
}

_Noreturn void __cxa_pure_virtual(void) { abort(); }
_Noreturn void __cxa_deleted_virtual(void) { abort(); }
