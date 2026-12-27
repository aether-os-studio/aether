#ifndef AETHER_INTERRUPT_H
#define AETHER_INTERRUPT_H

#include <aether/thread.h>

struct aether_interrupt_gate {
    uint32_t disabled;
    uint32_t pending;
};

int aether_interrupt_configure(uint64_t entry,
                               struct aether_interrupt_gate *gate);
int aether_thread_interrupt(aether_handle_t thread);
int aether_context_restore(const struct aether_registers *registers);

#endif
