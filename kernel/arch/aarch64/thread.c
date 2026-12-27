#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/page.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

/* The condition flags are the only PSTATE bits a program may set. */
#define PSTATE_NZCV UINT64_C(0xf0000000)
/* A kernel stack top is 16-byte aligned with a word reserved above it. */
#define STACK_RESERVED 16
#define THREAD_STACK_ORDER 3
/* x19-x30, pushed by a switch, x30 on top. */
#define CONTEXT_WORDS 12
extern void arch_fp_save(struct aether_registers *registers);
extern void arch_fp_restore(const struct aether_registers *registers);
extern void arch_thread_enter(void);

_Static_assert(offsetof(struct aether_registers, vectors) == 320,
               "vector state offset");
_Static_assert(offsetof(struct aether_registers, floating_control) == 2496,
               "floating control offset");

bool arch_registers_valid(const struct aether_registers *registers) {
    return (registers->flags & ~PSTATE_NZCV) == 0 && (registers->pc & 3) == 0 &&
           registers->pc >= PAGE_SIZE &&
           range_valid(registers->pc, 4, USER_LIMIT) &&
           (registers->stack & 15) == 0 && registers->stack >= PAGE_SIZE + 16 &&
           registers->stack <= USER_LIMIT;
}
bool arch_interrupt_entry_valid(uint64_t entry) {
    return (entry & 3) == 0 && entry >= PAGE_SIZE &&
           range_valid(entry, 4, USER_LIMIT);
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
    registers->general[0] = *saved_address;
    registers->general[30] = 0;
    return true;
}
void arch_thread_initialize(struct aether_registers *registers,
                            const struct aether_thread_options *options) {
    registers->pc = options->entry;
    registers->stack = options->stack;
    registers->general[0] = options->argument;
    registers->tls = options->tls < USER_LIMIT ? options->tls : 0;
}
void arch_thread_cpu_init(void) {
    struct cpu *cpu = arch_cpu_current();
    uint64_t midr;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    cpu->signature = (uint32_t)midr;
    cpu->arch.idle_stack_top = cpu->stack_top;
    *(struct cpu **)cpu->stack_top = cpu;
    cpu->arch.fp_owner = NULL;
}
uintptr_t arch_boot_stack_top(void) {
    extern char _boot_stack_top[];
    return (uintptr_t)_boot_stack_top - 16;
}

static void frame_to_registers(struct aether_registers *registers,
                               const struct arch_frame *frame) {
    memcpy(registers->general, frame->registers, sizeof(registers->general));
    registers->stack = frame->sp;
    registers->pc = frame->pc;
    registers->tls = frame->tls;
    registers->flags = frame->status & PSTATE_NZCV;
}

static void registers_to_frame(const struct aether_registers *registers,
                               struct arch_frame *frame) {
    memset(frame, 0, sizeof(*frame));
    memcpy(frame->registers, registers->general, sizeof(registers->general));
    frame->sp = registers->stack;
    frame->tls = registers->tls;
    frame->pc = registers->pc;
    /* EL0t with every exception unmasked. */
    frame->status = registers->flags & PSTATE_NZCV;
}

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
    uintptr_t *saved = (uintptr_t *)frame - CONTEXT_WORDS;
    memset(saved, 0, CONTEXT_WORDS * sizeof(*saved));
    saved[CONTEXT_WORDS - 1] = (uintptr_t)arch_thread_enter;
    thread->arch.context.sp = (uintptr_t)saved;
    return true;
}

/* There is no dirty bit for the FP unit, so its owner's state is saved at
   every switch away; the restore is skipped while nobody else used it. */
void arch_thread_state_save(struct thread *thread) {
    thread->registers.tls = thread_frame(thread)->tls;
    if (arch_cpu_current()->arch.fp_owner == thread)
        arch_fp_save(&thread->registers);
}

void arch_thread_state_restore(struct thread *thread) {
    struct cpu *cpu = arch_cpu_current();
    if (cpu->arch.fp_owner == thread)
        return;
    arch_fp_restore(&thread->registers);
    cpu->arch.fp_owner = thread;
}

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

void arch_thread_apply(const struct aether_registers *registers,
                       struct arch_frame *frame) {
    registers_to_frame(registers, frame);
    arch_cpu_current()->arch.fp_owner = NULL;
}
int arch_thread_set_tls(struct thread *thread, uint64_t pointer) {
    if (pointer >= USER_LIMIT)
        return AETHER_INVALID;
    thread->registers.tls = pointer;
    thread_frame(thread)->tls = pointer;
    return AETHER_OK;
}
int64_t arch_thread_pointer(struct thread *thread, uint32_t operation,
                            uint64_t pointer) {
    if (operation == AETHER_THREAD_READ_TLS)
        return (int64_t)thread_frame(thread)->tls;
    if (operation == AETHER_THREAD_WRITE_TLS)
        return arch_thread_set_tls(thread, pointer);
    return AETHER_NOT_SUPPORTED;
}
void arch_frame_result(struct arch_frame *frame, int result) {
    frame->registers[0] = (uint64_t)(int64_t)result;
}
void arch_thread_activate(struct thread *thread) {
    struct cpu *cpu = arch_cpu_current();
    uintptr_t top =
        thread != NULL ? thread->arch.stack_top : cpu->arch.idle_stack_top;
    cpu->stack_top = top;
    *(struct cpu **)top = cpu;
    if (thread != NULL)
        arch_thread_state_restore(thread);
    else
        /* The previous thread can migrate while this CPU is idle. */
        cpu->arch.fp_owner = NULL;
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
