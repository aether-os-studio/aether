#ifndef AETHER_INTERRUPT_H
#define AETHER_INTERRUPT_H

#include <aether/thread.h>
#include <stddef.h>

struct aether_interrupt_gate {
    uint32_t disabled;
    uint32_t pending;
};

int aether_interrupt_configure(uint64_t entry,
                               struct aether_interrupt_gate *gate);
int aether_thread_interrupt(aether_handle_t thread);

/* Install a synchronous exception handler on the calling thread (x86_64).
 * Configure an interrupt gate first. The handler receives the saved
 * registers, (vector << 32) | error, the fault address and the status.
 * A nonempty stack is used when the fault occurred outside that stack.
 * Pass zero for all arguments to remove the handler. */
int aether_fault_configure(uint64_t entry, uint64_t stack, size_t size);

int aether_context_restore(const struct aether_registers *registers);

#endif
