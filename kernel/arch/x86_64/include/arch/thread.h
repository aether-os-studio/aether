#ifndef ARCH_THREAD_H
#define ARCH_THREAD_H

#include <arch/platform.h>
#include <aether/thread.h>

#define ARCH_IO_PERMISSION_LIMIT 8

struct memory;
struct thread;
struct arch_frame;

struct arch_io_permission {
    struct memory *capability;
    uint32_t base;
    uint32_t length;
};

struct arch_thread {
    struct arch_io_permission io[ARCH_IO_PERMISSION_LIMIT];
    size_t io_count;
};

bool arch_registers_valid(const struct aether_registers *registers);
bool arch_interrupt_entry_valid(uint64_t entry);
bool arch_thread_interrupt(struct aether_registers *registers, uint64_t entry,
                           uint64_t *saved_address);
void arch_thread_initialize(struct aether_registers *registers,
                            const struct aether_thread_options *options);
void arch_thread_cpu_init(void);
void arch_thread_save(struct aether_registers *registers,
                      const struct arch_frame *frame);
void arch_thread_restore(const struct aether_registers *registers,
                         struct arch_frame *frame);
void arch_thread_idle_frame(struct arch_frame *frame);
void arch_thread_result(struct aether_registers *registers, int result);
int arch_thread_set_tls(struct thread *thread, uint64_t pointer);
int64_t arch_thread_pointer(struct thread *thread, uint32_t operation,
                            uint64_t pointer);
void arch_frame_result(struct arch_frame *frame, int result);
NORETURN void arch_thread_enter(const struct aether_registers *registers);
uintptr_t arch_boot_stack_top(void);
void arch_thread_activate(struct thread *thread);
void arch_thread_destroy(struct thread *thread);
int arch_thread_io_access(struct thread *thread, struct memory *memory,
                          uint32_t base, uint32_t length, bool enable);

#endif
