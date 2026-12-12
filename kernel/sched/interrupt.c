#include <kernel/thread.h>
#include <kernel/scheduler.h>
#include <kernel/wait.h>
#include <aether/interrupt.h>
#include <aether/syscall.h>
#include <arch/thread.h>

_Static_assert(sizeof(struct aether_interrupt_gate) == 8 &&
                   offsetof(struct aether_interrupt_gate, pending) == 4,
               "interrupt gate ABI");

int thread_interrupt_configure(uint64_t entry, uint64_t gate) {
    struct thread *thread = thread_current();
    if (entry != 0 || gate != 0) {
        if (!arch_interrupt_entry_valid(entry) || gate < PAGE_SIZE ||
            (gate & (_Alignof(struct aether_interrupt_gate) - 1)) != 0 ||
            !range_valid(gate, sizeof(struct aether_interrupt_gate),
                         USER_LIMIT))
            return AETHER_INVALID;
        struct aether_interrupt_gate state;
        int result = address_space_read(thread_address_space(thread), &state,
                                        gate, sizeof(state));
        if (result != AETHER_OK)
            return result;
        state.pending = 0;
        result = address_space_write(thread_address_space(thread), gate, &state,
                                     sizeof(state));
        if (result != AETHER_OK)
            return result;
    }
    uint64_t flags = wait_lock();
    thread->interrupt_entry = entry;
    thread->interrupt_gate = gate;
#if defined(__x86_64__)
    thread->arch.interrupt_tls =
        (uint64_t)arch_thread_pointer(thread, AETHER_THREAD_READ_TLS, 0);
#endif
    thread->interrupt_wait_pending = false;
    atomic_store_explicit(&thread->interrupt_pending, false,
                          memory_order_release);
    wait_unlock(flags);
    return AETHER_OK;
}

int thread_context_restore(const struct aether_registers *registers) {
    if (!arch_registers_valid(registers))
        return AETHER_INVALID;
    struct thread *thread = thread_current();
    thread->registers = *registers;
    thread->restore_pending = true;
    return AETHER_OK;
}

int thread_fault_configure(uint64_t entry, uint64_t stack, uint64_t size) {
    struct thread *thread = thread_current();
    if (entry != 0 &&
        (!arch_interrupt_entry_valid(entry) || thread->interrupt_gate == 0))
        return AETHER_INVALID;
    if (size == 0 ? stack != 0
                  : entry == 0 || stack < PAGE_SIZE ||
                        !range_valid(stack, size, USER_LIMIT))
        return AETHER_INVALID;
    thread->fault_entry = entry;
    thread->fault_stack = stack;
    thread->fault_stack_size = size;
    return AETHER_OK;
}

bool thread_interrupt_prepare(struct thread *thread) {
    if (!atomic_load_explicit(&thread->interrupt_pending, memory_order_acquire))
        return true;
    /* A remote CPU may hold the signal stack's mapping range while waiting
     * for this CPU to acknowledge its TLB shootdown. */
    uint64_t irq_flags = arch_irq_save();
    arch_irq_enable();
    struct address_space *space = thread_address_space(thread);
    struct aether_interrupt_gate state;
    uint64_t gate = thread->interrupt_gate;
    int result = address_space_read(space, &state, gate, sizeof(state));
    if (result == AETHER_OK && state.disabled != 0) {
        uint32_t pending = 1;
        result = address_space_write(
            space, gate + offsetof(struct aether_interrupt_gate, pending),
            &pending, sizeof(pending));
    } else if (result == AETHER_OK) {
        uint64_t flags = wait_lock();
        atomic_store_explicit(&thread->interrupt_pending, false,
                              memory_order_release);
        thread->interrupt_wait_pending = false;
        wait_unlock(flags);
        struct aether_registers registers;
        arch_thread_frame_load(thread, &registers);
        struct aether_registers saved = registers;
        uint64_t address;
        if (!arch_thread_interrupt(&registers, thread->interrupt_entry,
                                   &address)) {
            result = AETHER_FAULT;
        } else {
#if defined(__x86_64__)
            arch_thread_interrupt_segment(thread, &registers);
#endif
            result = address_space_write(space, address, &saved, sizeof(saved));
            if (result == AETHER_OK) {
                arch_thread_frame_store(thread, &registers);
                state = (struct aether_interrupt_gate){.disabled = 1};
                result =
                    address_space_write(space, gate, &state, sizeof(state));
            }
        }
    }
    arch_irq_restore(irq_flags);
    if (result == AETHER_OK)
        return true;
    thread_stop(thread, AETHER_EXIT_FAULT, result);
    return false;
}
