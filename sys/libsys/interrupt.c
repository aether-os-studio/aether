#include <aether/interrupt.h>
#include <aether/syscall.h>

int aether_interrupt_configure(uint64_t entry,
                               struct aether_interrupt_gate *gate) {
    return (int)aether_call6(AETHER_SYS_INTERRUPT_CONFIGURE, entry,
                             (uintptr_t)gate, 0, 0, 0, 0);
}

int aether_thread_interrupt(aether_handle_t thread) {
    return (int)aether_call6(AETHER_SYS_THREAD_INTERRUPT, thread, 0, 0, 0, 0,
                             0);
}

int aether_fault_configure(uint64_t entry, uint64_t stack, size_t size) {
    return (int)aether_call6(AETHER_SYS_FAULT_CONFIGURE, entry, stack, size, 0,
                             0, 0);
}

int aether_context_restore(const struct aether_registers *registers) {
    return (int)aether_call6(AETHER_SYS_CONTEXT_RESTORE, (uintptr_t)registers,
                             0, 0, 0, 0, 0);
}
