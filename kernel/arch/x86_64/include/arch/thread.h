#ifndef ARCH_THREAD_H
#define ARCH_THREAD_H

#include <arch/platform.h>
#include <arch/segments.h>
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

/* What a switch keeps of a thread: the registers a call does not save, pushed
   on the thread's own kernel stack, and the stack they are pushed on. */
struct arch_context {
    uintptr_t sp;
};

struct arch_thread {
    struct arch_io_permission io[ARCH_IO_PERMISSION_LIMIT];
    size_t io_count;
    struct arch_context context;
    uintptr_t stack_top;
    void *stack_allocation;
    uint64_t tls_descriptors[X86_TLS_COUNT];
    uint64_t interrupt_tls;
};

bool arch_registers_valid(const struct aether_registers *registers);
bool arch_interrupt_entry_valid(uint64_t entry);
bool arch_thread_interrupt(struct aether_registers *registers, uint64_t entry,
                           uint64_t *saved_address);
void arch_thread_initialize(struct aether_registers *registers,
                            const struct aether_thread_options *options);
void arch_thread_cpu_init(void);
/* The stack a thread runs its kernel code on, and the frame of the program it
   last entered the kernel with, which stays on that stack. */
bool arch_thread_create(struct thread *thread);
void arch_context_switch(struct arch_context *previous,
                         struct arch_context *next);
void arch_thread_state_save(struct thread *thread);
void arch_thread_state_restore(struct thread *thread);
void arch_thread_fp_load(struct thread *thread);
void arch_thread_interrupt_segment(const struct thread *thread,
                                   struct aether_registers *registers);
int arch_thread_set_area(struct thread *thread, uintptr_t address);
void arch_thread_frame_load(const struct thread *thread,
                            struct aether_registers *registers);
void arch_thread_frame_store(struct thread *thread,
                             const struct aether_registers *registers);
void arch_thread_frame_result(struct thread *thread, int result);
void arch_thread_apply(const struct aether_registers *registers,
                       struct arch_frame *frame);
int arch_thread_set_tls(struct thread *thread, uint64_t pointer);
int64_t arch_thread_pointer(struct thread *thread, uint32_t operation,
                            uint64_t pointer);
void arch_frame_result(struct arch_frame *frame, int result);
uintptr_t arch_boot_stack_top(void);
void arch_thread_activate(struct thread *thread);
void arch_thread_destroy(struct thread *thread);
int arch_thread_io_access(struct thread *thread, struct memory *memory,
                          uint32_t base, uint32_t length, bool enable);

#endif
