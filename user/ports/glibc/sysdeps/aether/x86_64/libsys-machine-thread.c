#include <aether/syscall.h>

uint64_t aether_thread_entry_stack(uint64_t top) {
    return (top & ~UINT64_C(15)) - 8;
}

int aether_thread_redirect(aether_handle_t thread, uint64_t entry,
                           uint64_t stack, uint64_t argument) {
    struct aether_registers registers;
    int result = aether_get_registers(thread, &registers);
    if (result != AETHER_OK)
        return result;
    registers.pc = entry;
    registers.stack = stack;
    registers.general[5] = argument;
    return aether_set_registers(thread, &registers);
}
