#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/page.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

#define SSTATUS_SPIE UINT32_C(0x20)
#define SSTATUS_FS_MASK (UINT32_C(3) << 13)
#define SSTATUS_FS_CLEAN (UINT32_C(2) << 13)
#define SSTATUS_FS_DIRTY (UINT32_C(3) << 13)
/* A kernel stack top is 16-byte aligned and holds the processor pointer that an
   entry from user mode reloads `tp` from, in its first word. */
#define STACK_RESERVED 16
/* A thread's own stack holds the same call chains the processor's did, and the
   frame of the program it is in at the top of it. */
#define THREAD_STACK_ORDER 3
/* The callee-saved registers a switch pushes, `ra` last and on top. */
#define CONTEXT_WORDS 13

extern void arch_fp_save(struct aether_registers *registers);
extern void arch_fp_restore(const struct aether_registers *registers);
extern void arch_thread_enter(void);

static void fp_status_set(uintptr_t value) {
    __asm__ volatile("csrc sstatus, %0" ::"r"(SSTATUS_FS_MASK) : "memory");
    if (value != 0)
        __asm__ volatile("csrs sstatus, %0" ::"r"(value) : "memory");
}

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
    /* This processor's own stack, which only its idle flow runs on: a thread's
       stack takes its place at every switch. */
    arch_cpu_current()->arch.idle_stack_top = arch_cpu_current()->stack_top;
    *(struct cpu **)arch_cpu_current()->stack_top = arch_cpu_current();
    arch_cpu_current()->arch.fp_owner = NULL;
    fp_status_set(0);
}

uintptr_t arch_boot_stack_top(void) {
    extern char _boot_stack_top[];
    return (uintptr_t)_boot_stack_top - 16;
}

static void frame_to_registers(struct aether_registers *registers,
                               const struct arch_frame *frame) {
    for (size_t index = 0; index < ARRAY_SIZE(registers->general); ++index)
        registers->general[index] = frame->registers[index + 1];
    registers->stack = frame->registers[2];
    registers->pc = frame->pc;
    registers->tls = frame->registers[4];
    registers->flags = 0;
}

static void registers_to_frame(const struct aether_registers *registers,
                               struct arch_frame *frame) {
    memset(frame, 0, sizeof(*frame));
    for (size_t index = 0; index < ARRAY_SIZE(registers->general); ++index)
        frame->registers[index + 1] = (uint32_t)registers->general[index];
    frame->registers[2] = (uint32_t)registers->stack;
    frame->registers[4] = (uint32_t)registers->tls;
    frame->pc = (uint32_t)registers->pc;
    frame->status = SSTATUS_SPIE | SSTATUS_FS_CLEAN;
}

/* Where a program left the kernel: at the top of its own thread's stack, which
   is where every entry into the kernel leaves it for the next switch. */
static struct arch_frame *thread_frame(const struct thread *thread) {
    return (struct arch_frame *)(thread->arch.stack_top -
                                 sizeof(struct arch_frame));
}

bool arch_thread_create(struct thread *thread) {
    thread->arch.stack_allocation = page_alloc(THREAD_STACK_ORDER);
    if (thread->arch.stack_allocation == NULL)
        return false;
    thread->arch.stack_top = (uintptr_t)thread->arch.stack_allocation +
                             (PAGE_SIZE << THREAD_STACK_ORDER) - STACK_RESERVED;
    struct arch_frame *frame = thread_frame(thread);
    registers_to_frame(&thread->registers, frame);
    /* Below that frame, the one the switch keeps: the callee-saved registers,
       and the entry a thread is resumed into before it has ever run. */
    uintptr_t *saved = (uintptr_t *)frame - CONTEXT_WORDS;
    saved[CONTEXT_WORDS - 1] = (uintptr_t)arch_thread_enter;
    thread->arch.context.sp = (uintptr_t)saved;
    return true;
}

/* The floating point registers are in the processor rather than the frame. */
void arch_thread_state_save(struct thread *thread) {
    struct cpu *cpu = arch_cpu_current();
    thread->registers.tls = thread_frame(thread)->registers[4];
    uintptr_t status;
    __asm__ volatile("csrr %0, sstatus" : "=r"(status) : : "memory");
    if (cpu->arch.fp_owner == thread &&
        (status & SSTATUS_FS_MASK) == SSTATUS_FS_DIRTY)
        arch_fp_save(&thread->registers);
    struct arch_frame *frame = thread_frame(thread);
    frame->status = (frame->status & ~SSTATUS_FS_MASK) | SSTATUS_FS_CLEAN;
    fp_status_set(0);
}

void arch_thread_state_restore(struct thread *thread) {
    struct cpu *cpu = arch_cpu_current();
    if (cpu->arch.fp_owner == thread) {
        fp_status_set(SSTATUS_FS_CLEAN);
        return;
    }
    fp_status_set(SSTATUS_FS_CLEAN);
    arch_fp_restore(&thread->registers);
    /* Loading fcsr dirties the state; it is clean now that it is in memory. */
    fp_status_set(SSTATUS_FS_CLEAN);
    cpu->arch.fp_owner = thread;
}

/* What the thread kept of its own, with the registers of the frame on the
   top: the frame is where the program is, and the rest is where it stays. */
void arch_thread_frame_load(const struct thread *thread,
                            struct aether_registers *registers) {
    *registers = thread->registers;
    frame_to_registers(registers, thread_frame(thread));
}

void arch_thread_frame_store(struct thread *thread,
                             const struct aether_registers *registers) {
    thread->registers = *registers;
    registers_to_frame(registers, thread_frame(thread));
}

void arch_thread_frame_result(struct thread *thread, int result) {
    arch_frame_result(thread_frame(thread), result);
}

/* A register set as a thread last wrote it, put back in the frame it returned
   through: what a program that restores a context asks for. */
void arch_thread_apply(const struct aether_registers *registers,
                       struct arch_frame *frame) {
    registers_to_frame(registers, frame);
    arch_cpu_current()->arch.fp_owner = NULL;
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

void arch_thread_activate(struct thread *thread) {
    struct cpu *cpu = arch_cpu_current();
    /* The stack the next entry into the kernel is taken on: the thread's own
       while it runs, this processor's while its idle flow does. */
    uintptr_t top =
        thread != NULL ? thread->arch.stack_top : cpu->arch.idle_stack_top;
    cpu->stack_top = top;
    *(struct cpu **)top = cpu;
    if (thread != NULL)
        arch_thread_state_restore(thread);
    else {
        cpu->arch.fp_owner = NULL;
        fp_status_set(0);
    }
}

void arch_thread_destroy(struct thread *thread) {
    if (thread->arch.stack_allocation != NULL)
        (void)page_free(thread->arch.stack_allocation);
    thread->arch.stack_allocation = NULL;
}

int arch_thread_io_access(struct thread *thread, struct memory *memory,
                          uint32_t base, uint32_t length, bool enable) {
    (void)thread;
    (void)memory;
    (void)base;
    (void)length;
    (void)enable;
    return AETHER_NOT_SUPPORTED;
}
