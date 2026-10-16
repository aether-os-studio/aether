#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

#define SSTATUS_SPIE UINT32_C(0x20)
#define SSTATUS_SPP UINT32_C(0x100)
#define SSTATUS_FS (UINT32_C(3) << 13)

extern void arch_fp_save(struct aether_registers *registers);
extern void arch_fp_restore(const struct aether_registers *registers);
extern void arch_idle_resume(void);
extern NORETURN void arch_enter_frame(const struct arch_frame *frame);

bool arch_registers_valid(const struct aether_registers *registers) {
    return registers->flags == 0 && (registers->pc & 1) == 0 &&
           registers->pc >= PAGE_SIZE &&
           range_valid(registers->pc, 2, USER_LIMIT) &&
           (registers->stack & 15) == 0 && registers->stack >= PAGE_SIZE + 16 &&
           registers->stack <= USER_LIMIT && registers->tls < USER_LIMIT;
}

bool arch_interrupt_entry_valid(uint64_t entry) {
    return (entry & 1) == 0 && entry >= PAGE_SIZE &&
           range_valid(entry, 2, USER_LIMIT);
}

bool arch_thread_interrupt(struct aether_registers *registers, uint64_t entry,
                           uint64_t *saved_address) {
    uint64_t size = ALIGN_UP(sizeof(*registers), 16);
    if (registers->stack < PAGE_SIZE + size + AETHER_VECTOR_STATE_ALIGNMENT ||
        registers->stack > USER_LIMIT)
        return false;

    *saved_address =
        ALIGN_DOWN(registers->stack - size, AETHER_VECTOR_STATE_ALIGNMENT);
    registers->stack = *saved_address;
    registers->pc = entry;
    registers->general[9] = *saved_address;
    registers->general[0] = 0;
    return true;
}

void arch_thread_initialize(struct aether_registers *registers,
                            const struct aether_thread_options *options) {
    registers->pc = options->entry;
    registers->stack = options->stack;
    registers->general[9] = options->argument;
    registers->tls = options->tls < USER_LIMIT ? options->tls : 0;
}

void arch_thread_cpu_init(void) {
    *(struct cpu **)arch_cpu_current()->stack_top = arch_cpu_current();
    __asm__ volatile("csrs sstatus, %0" ::"r"(SSTATUS_FS) : "memory");
}

uintptr_t arch_boot_stack_top(void) {
    extern char _boot_stack_top[];
    return (uintptr_t)_boot_stack_top - 16;
}

void arch_thread_save(struct aether_registers *registers,
                      const struct arch_frame *frame) {
    for (size_t index = 0; index < ARRAY_SIZE(registers->general); ++index)
        registers->general[index] = frame->registers[index + 1];
    registers->stack = frame->registers[2];
    registers->pc = frame->pc;
    registers->tls = frame->registers[4];
    registers->flags = 0;
    arch_fp_save(registers);
}

void arch_thread_restore(const struct aether_registers *registers,
                         struct arch_frame *frame) {
    memset(frame, 0, sizeof(*frame));

    for (size_t index = 0; index < ARRAY_SIZE(registers->general); ++index)
        frame->registers[index + 1] = (uint32_t)registers->general[index];
    frame->registers[2] = (uint32_t)registers->stack;
    frame->registers[4] = (uint32_t)registers->tls;
    frame->pc = (uint32_t)registers->pc;
    frame->status = SSTATUS_SPIE | SSTATUS_FS;
    arch_fp_restore(registers);
}

void arch_thread_idle_frame(struct arch_frame *frame) {
    memset(frame, 0, sizeof(*frame));
    frame->pc = (uint32_t)(uintptr_t)arch_idle_resume;
    frame->registers[2] = (uint32_t)(uintptr_t)arch_cpu_current()->stack_top;
    frame->registers[4] = (uint32_t)(uintptr_t)arch_cpu_current();
    frame->status = SSTATUS_SPIE | SSTATUS_SPP | SSTATUS_FS;
}

void arch_thread_result(struct aether_registers *registers, int result) {
    registers->general[9] = (uint64_t)(int64_t)result;
}

int arch_thread_set_tls(struct thread *thread, uint64_t pointer) {
    if (pointer >= USER_LIMIT)
        return AETHER_INVALID;
    thread->registers.tls = pointer;
    return AETHER_OK;
}

int64_t arch_thread_pointer(struct thread *thread, uint32_t operation,
                            uint64_t pointer) {
    if (operation == AETHER_THREAD_READ_TLS)
        return (int64_t)thread->registers.tls;
    if (operation == AETHER_THREAD_WRITE_TLS)
        return arch_thread_set_tls(thread, pointer);
    return AETHER_NOT_SUPPORTED;
}

void arch_frame_result(struct arch_frame *frame, int result) {
    frame->registers[10] = (uint32_t)result;
}

NORETURN void arch_thread_enter(const struct aether_registers *registers) {
    struct arch_frame frame;
    arch_thread_restore(registers, &frame);
    arch_enter_frame(&frame);
}

void arch_thread_activate(struct thread *thread) { (void)thread; }
void arch_thread_destroy(struct thread *thread) { (void)thread; }
int arch_thread_io_access(struct thread *thread, struct memory *memory,
                          uint32_t base, uint32_t length, bool enable) {
    (void)thread;
    (void)memory;
    (void)base;
    (void)length;
    (void)enable;
    return AETHER_NOT_SUPPORTED;
}
