#include <aether/interrupt.h>
#include <aether/syscall.h>

extern long __aether_linux_raw(long, unsigned long, unsigned long,
                               unsigned long, unsigned long, unsigned long,
                               unsigned long) attribute_hidden;

void __aether_linux_gateway(struct aether_registers *saved) attribute_hidden
    __attribute__((noreturn));

void __aether_linux_gateway(struct aether_registers *saved) {
    saved->general[9] = __aether_linux_raw(
        saved->general[16], saved->general[9], saved->general[10],
        saved->general[11], saved->general[12], saved->general[13],
        saved->general[14]);
    (void)aether_context_restore(saved);
    aether_program_exit(127);
}
