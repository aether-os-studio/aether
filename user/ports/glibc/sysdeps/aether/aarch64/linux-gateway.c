#include <aether/interrupt.h>
#include <aether/syscall.h>

extern long __aether_linux_raw(long, unsigned long, unsigned long,
                               unsigned long, unsigned long, unsigned long,
                               unsigned long) attribute_hidden;

void __aether_linux_gateway(struct aether_registers *saved) attribute_hidden
    __attribute__((noreturn));

/* A Linux `svc #0`: the number in x8, arguments in x0-x5, result in x0. */
void __aether_linux_gateway(struct aether_registers *saved) {
    saved->general[0] = __aether_linux_raw(saved->general[8], saved->general[0],
                                           saved->general[1], saved->general[2],
                                           saved->general[3], saved->general[4],
                                           saved->general[5]);
    (void)aether_context_restore(saved);
    aether_program_exit(127);
}
