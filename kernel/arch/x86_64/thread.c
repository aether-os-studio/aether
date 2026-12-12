#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/memory.h>
#include <kernel/page.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

#define USER_FLAGS UINT64_C(0x0000000000000dd5)
#define USER_TRAMPOLINE_CLEAR_FLAGS UINT64_C(0x500)
#define USER_STATUS (UINT64_C(0x202))
#define IA32_FS_BASE UINT32_C(0xc0000100)
#define USER_RED_ZONE_SIZE UINT64_C(128)
/* A thread's own stack holds the same call chains the processor's did, and the
   frame of the program it is in at the top of it. */
#define THREAD_STACK_ORDER 3

static uint8_t initial_extended_state[AETHER_VECTOR_STATE_BYTES]
    __attribute__((aligned(AETHER_VECTOR_STATE_ALIGNMENT)));
static atomic_bool initial_state_ready;

/* XSAVE's header follows the 512-byte legacy area. */
#define X86_XSTATE_BV_OFFSET 512U
#define X86_MXCSR_OFFSET 24U
#define X86_MXCSR_MASK_OFFSET 28U

/* Save and restore the vector unit, in whatever amount this processor has. */
static void vector_state_save(struct aether_registers *registers) {
    if (x86_vector_state_bytes == 0) {
        __asm__ volatile("fxsave64 %0" : "=m"(registers->vectors) : : "memory");
        return;
    }
    uint32_t mask = (uint32_t)x86_vector_state_mask;
    if (x86_xsaveopt) {
        __asm__ volatile("xsaveopt64 %0"
                         : "=m"(registers->vectors)
                         : "a"(mask), "d"(mask)
                         : "memory");
        return;
    }
    __asm__ volatile("xsave64 %0"
                     : "=m"(registers->vectors)
                     : "a"(mask), "d"(mask)
                     : "memory");
}

static void vector_state_restore(const struct aether_registers *registers) {
    if (x86_vector_state_bytes == 0) {
        __asm__ volatile("fxrstor64 %0" : : "m"(registers->vectors) : "memory");
        return;
    }
    uint32_t mask = (uint32_t)x86_vector_state_mask;
    uint64_t states;
    memcpy(&states, registers->vectors + X86_XSTATE_BV_OFFSET, sizeof(states));
    if ((states & ~x86_vector_state_mask) != 0) {
        /* Unsupported state bits would fault XRSTOR. */
        __asm__ volatile("fxrstor64 %0" : : "m"(registers->vectors) : "memory");
        return;
    }
    __asm__ volatile("xrstor64 %0"
                     :
                     : "m"(registers->vectors), "a"(mask), "d"(mask)
                     : "memory");
}

extern void arch_thread_enter(void);
void arch_descriptor_cpu_init(void);

_Static_assert(offsetof(struct cpu, arch) +
                       offsetof(struct arch_cpu, syscall_stack) ==
                   64,
               "syscall GS offset mismatch");

/* Where the alignment of the vector area comes from, since two of the three
 * places a register block is built are not the compiler's to choose. */
_Static_assert(_Alignof(struct aether_registers) ==
                   AETHER_VECTOR_STATE_ALIGNMENT,
               "vector state alignment");

static bool canonical_user(uint64_t address) {
    return address >= PAGE_SIZE && address < USER_LIMIT;
}

static uint16_t read_fs(void) {
    uint16_t selector;
    __asm__ volatile("movw %%fs, %0" : "=r"(selector));
    return selector;
}

static uint16_t read_gs(void) {
    uint16_t selector;
    __asm__ volatile("movw %%gs, %0" : "=r"(selector));
    return selector;
}

static uint16_t read_ds(void) {
    uint16_t selector;
    __asm__ volatile("movw %%ds, %0" : "=r"(selector));
    return selector;
}

static uint16_t read_es(void) {
    uint16_t selector;
    __asm__ volatile("movw %%es, %0" : "=r"(selector));
    return selector;
}

static bool tls_selector(uint16_t selector) {
    return (selector & 7) == 3 && (selector >> 3) >= X86_TLS_FIRST &&
           (selector >> 3) < X86_TLS_FIRST + X86_TLS_COUNT;
}

static uint16_t user_selector(uint16_t selector, const struct arch_cpu *cpu) {
    if (selector == X86_USER_DS || selector == X86_USER_CS32 ||
        selector == X86_USER_CS64 ||
        (tls_selector(selector) && cpu->gdt[selector >> 3] != 0))
        return selector;
    return 0;
}

static void restore_segments(struct thread *thread) {
    struct arch_cpu *cpu = &arch_cpu_current()->arch;
    uint64_t segments = thread->registers.general[AETHER_X86_SEGMENTS_REGISTER];
    uint64_t data =
        thread->registers.general[AETHER_X86_DATA_SEGMENTS_REGISTER];
    uint16_t fs = user_selector((uint16_t)(segments >> 32), cpu);
    uint16_t gs = user_selector((uint16_t)(segments >> 16), cpu);
    uint16_t ds = user_selector((uint16_t)data, cpu);
    uint16_t es = user_selector((uint16_t)(data >> 16), cpu);
    if (read_ds() != ds || tls_selector(ds))
        __asm__ volatile("movw %0, %%ds" : : "r"(ds) : "memory");
    if (read_es() != es || tls_selector(es))
        __asm__ volatile("movw %0, %%es" : : "r"(es) : "memory");
    if (read_fs() != fs || tls_selector(fs))
        __asm__ volatile("movw %0, %%fs" : : "r"(fs) : "memory");
    if (read_gs() != gs || tls_selector(gs)) {
        uint64_t flags = arch_irq_save();
        __asm__ volatile("swapgs\n\tmovw %0, %%gs\n\tswapgs"
                         :
                         : "r"(gs)
                         : "memory");
        arch_irq_restore(flags);
    }
    x86_fs_base_write(thread->registers.tls);
    x86_user_gs_base_write(thread->registers.general[15]);
}

static bool vector_state_valid(const struct aether_registers *registers) {
    uint32_t mxcsr, supported;
    memcpy(&mxcsr, registers->vectors + X86_MXCSR_OFFSET, sizeof(mxcsr));
    memcpy(&supported, initial_extended_state + X86_MXCSR_MASK_OFFSET,
           sizeof(supported));
    if ((mxcsr & ~(supported != 0 ? supported : UINT32_C(0xffbf))) != 0)
        return false;
    if (x86_vector_state_bytes == 0)
        return true;
    struct {
        uint64_t states, compacted, reserved[6];
    } image;
    memcpy(&image, registers->vectors + X86_XSTATE_BV_OFFSET, sizeof(image));
    if ((image.states & ~x86_vector_state_mask) != 0 || image.compacted != 0)
        return false;
    for (size_t index = 0; index < ARRAY_SIZE(image.reserved); ++index)
        if (image.reserved[index] != 0)
            return false;
    return true;
}

bool arch_registers_valid(const struct aether_registers *registers) {
    uint16_t code = (uint16_t)registers->general[AETHER_X86_SEGMENTS_REGISTER];
    return canonical_user(registers->pc) &&
           registers->stack >= PAGE_SIZE + 16 &&
           registers->stack <= USER_LIMIT &&
           (code == 0 || code == X86_USER_CS64 ||
            (code == X86_USER_CS32 && registers->pc <= UINT32_MAX &&
             registers->stack <= UINT32_MAX)) &&
           (registers->flags & ~USER_FLAGS) == 0 &&
           registers->tls < USER_LIMIT && registers->general[15] < USER_LIMIT &&
           vector_state_valid(registers);
}

bool arch_interrupt_entry_valid(uint64_t entry) {
    return canonical_user(entry);
}

/* The register block an interrupt leaves on the user's stack is the one
 * instance of the type that no compiler placed: the address is computed here,
 * and the program that receives it is written against a parameter of type
 * `struct aether_registers *`, so it is entitled to treat it as one -- to copy
 * it, or to hand it to something that does. */
bool arch_thread_interrupt(struct aether_registers *registers, uint64_t entry,
                           uint64_t *saved_address) {
    uint64_t size = ALIGN_UP(sizeof(*registers), AETHER_VECTOR_STATE_ALIGNMENT);
    if (registers->stack < PAGE_SIZE + USER_RED_ZONE_SIZE + size + 8 ||
        registers->stack > USER_LIMIT)
        return false;
    *saved_address = ALIGN_DOWN(registers->stack - USER_RED_ZONE_SIZE - size,
                                AETHER_VECTOR_STATE_ALIGNMENT);
    registers->stack = *saved_address - 8;
    registers->pc = entry;
    registers->flags &= ~USER_TRAMPOLINE_CLEAR_FLAGS;
    registers->general[5] = *saved_address;
    return true;
}

void arch_thread_interrupt_segment(const struct thread *thread,
                                   struct aether_registers *registers) {
    uint64_t *segments = &registers->general[AETHER_X86_SEGMENTS_REGISTER];
    if (tls_selector((uint16_t)(*segments >> 32))) {
        registers->tls = thread->arch.interrupt_tls;
        *segments &= ~(UINT64_C(0xffff) << 32);
    }
    *segments = (*segments & ~UINT64_C(0xffff)) | X86_USER_CS64;
}

void arch_thread_initialize(struct aether_registers *registers,
                            const struct aether_thread_options *options) {
    registers->pc = options->entry;
    registers->stack = options->stack;
    registers->general[5] = options->argument;
    registers->general[AETHER_X86_DATA_SEGMENTS_REGISTER] =
        X86_USER_DS | (X86_USER_DS << 16);
    registers->tls = options->tls < USER_LIMIT ? options->tls : 0;
    memcpy(registers->vectors, initial_extended_state,
           sizeof(initial_extended_state));
}

void arch_thread_cpu_init(void) {
    /* This processor's own stack, which only its idle flow runs on: a thread's
       stack takes its place at every switch. */
    arch_cpu_current()->arch.idle_stack_top = arch_cpu_current()->stack_top;
    arch_cpu_current()->arch.fp_owner = NULL;
    arch_descriptor_cpu_init();
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(
            &initial_state_ready, &expected, true, memory_order_acq_rel,
            memory_order_acquire))
        return;
    if (x86_vector_state_bytes == 0) {
        /* Preserve the default legacy state for new threads. */
        __asm__ volatile("fxsave64 %0"
                         : "=m"(initial_extended_state)
                         :
                         : "memory");
        return;
    }
    /* Clear all enabled states before capturing a new thread's image. */
    uint32_t mask = (uint32_t)x86_vector_state_mask;
    memset(initial_extended_state, 0, sizeof(initial_extended_state));
    /* XRSTOR loads MXCSR even when SSE's state bit is clear. */
    const uint32_t mxcsr = 0x1f80;
    memcpy(initial_extended_state + X86_MXCSR_OFFSET, &mxcsr, sizeof(mxcsr));
    __asm__ volatile("xrstor64 %0"
                     :
                     : "m"(initial_extended_state), "a"(mask), "d"(mask)
                     : "memory");
    __asm__ volatile("xsave64 %0"
                     : "=m"(initial_extended_state)
                     : "a"(mask), "d"(mask)
                     : "memory");
}

static void frame_to_registers(struct aether_registers *registers,
                               const struct arch_frame *frame) {
    registers->general[0] = frame->rax;
    registers->general[1] = frame->rbx;
    registers->general[2] = frame->rcx;
    registers->general[3] = frame->rdx;
    registers->general[4] = frame->rsi;
    registers->general[5] = frame->rdi;
    registers->general[6] = frame->rbp;
    registers->general[7] = frame->r8;
    registers->general[8] = frame->r9;
    registers->general[9] = frame->r10;
    registers->general[10] = frame->r11;
    registers->general[11] = frame->r12;
    registers->general[12] = frame->r13;
    registers->general[13] = frame->r14;
    registers->general[14] = frame->r15;
    registers->stack = frame->stack;
    registers->pc = frame->pc;
    registers->flags = frame->status & USER_FLAGS;
    uint64_t *segments = &registers->general[AETHER_X86_SEGMENTS_REGISTER];
    *segments = (*segments & UINT64_C(0x0000ffffffff0000)) |
                (uint16_t)frame->code |
                ((uint64_t)(uint16_t)frame->segment << 48);
}

static void registers_to_frame(const struct aether_registers *registers,
                               struct arch_frame *frame) {
    frame->swapgs = 1;
    frame->rax = registers->general[0];
    frame->rbx = registers->general[1];
    frame->rcx = registers->general[2];
    frame->rdx = registers->general[3];
    frame->rsi = registers->general[4];
    frame->rdi = registers->general[5];
    frame->rbp = registers->general[6];
    frame->r8 = registers->general[7];
    frame->r9 = registers->general[8];
    frame->r10 = registers->general[9];
    frame->r11 = registers->general[10];
    frame->r12 = registers->general[11];
    frame->r13 = registers->general[12];
    frame->r14 = registers->general[13];
    frame->r15 = registers->general[14];
    frame->pc = registers->pc;
    uint16_t code = (uint16_t)registers->general[AETHER_X86_SEGMENTS_REGISTER];
    frame->code = code == X86_USER_CS32 ? X86_USER_CS32 : X86_USER_CS64;
    frame->status = (registers->flags & USER_FLAGS) | USER_STATUS;
    frame->stack = registers->stack;
    frame->segment = X86_USER_DS;
    frame->vector =
        (registers->pc < USER_LIMIT && registers->general[2] == registers->pc &&
         registers->general[10] ==
             ((registers->flags & USER_FLAGS) | USER_STATUS))
            ? X86_SYSCALL_FRAME
            : 0;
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
                             (PAGE_SIZE << THREAD_STACK_ORDER);
    struct arch_frame *frame = thread_frame(thread);
    registers_to_frame(&thread->registers, frame);
    /* Below that frame, the one the switch keeps: the callee-saved registers,
       and the entry a thread is resumed into before it has ever run. */
    uintptr_t *saved = (uintptr_t *)frame - 7;
    saved[6] = (uintptr_t)arch_thread_enter;
    thread->arch.context.sp = (uintptr_t)saved;
    return true;
}

/* The segment registers and the vector unit, which are in the processor rather
   than in the frame. The vector unit is saved only when the thread owns it. */
void arch_thread_state_save(struct thread *thread) {
    thread->registers.tls = x86_fs_base();
    thread->registers.general[15] = x86_user_gs_base();
    thread->registers.general[AETHER_X86_SEGMENTS_REGISTER] =
        ((uint64_t)read_fs() << 32) | ((uint64_t)read_gs() << 16);
    thread->registers.general[AETHER_X86_DATA_SEGMENTS_REGISTER] =
        (uint64_t)read_ds() | ((uint64_t)read_es() << 16);
    struct cpu *cpu = arch_cpu_current();
    if (cpu->arch.fp_owner != thread)
        return;
    x86_cpu_clear_ts();
    vector_state_save(&thread->registers);
    cpu->arch.fp_owner = NULL;
}

void arch_thread_state_restore(struct thread *thread) {
    x86_cpu_clear_ts();
    restore_segments(thread);
    vector_state_restore(&thread->registers);
    arch_cpu_current()->arch.fp_owner = thread;
}

void arch_thread_fp_load(struct thread *thread) {
    x86_cpu_clear_ts();
    vector_state_restore(&thread->registers);
    arch_cpu_current()->arch.fp_owner = thread;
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
}

/* Linux i386's user_desc layout. The hardware descriptor is rebuilt with
 * user privilege and a data segment type regardless of the input. */
int arch_thread_set_area(struct thread *thread, uintptr_t address) {
    struct {
        int32_t entry;
        uint32_t base, limit, flags;
    } user;
    struct address_space *space = thread_address_space(thread);
    if (address_space_read(space, &user, address, sizeof(user)) != AETHER_OK)
        return -14; /* EFAULT */

    bool empty = user.base == 0 && user.limit == 0 &&
                 (user.flags == 0 || user.flags == 0x28);
    if (!empty && ((user.flags & 1) == 0 || (user.flags & 0x24) != 0))
        return -22; /* EINVAL */

    uint64_t *descriptors = thread->arch.tls_descriptors;
    int32_t entry = user.entry;
    if (entry == -1) {
        entry = X86_TLS_FIRST;
        while (entry < X86_TLS_FIRST + X86_TLS_COUNT &&
               descriptors[entry - X86_TLS_FIRST] != 0)
            ++entry;
        if (entry == X86_TLS_FIRST + X86_TLS_COUNT)
            return -3; /* ESRCH */
        if (address_space_write(space, address, &entry, sizeof(entry)) !=
            AETHER_OK)
            return -14; /* EFAULT */
    } else if (entry < X86_TLS_FIRST ||
               entry >= X86_TLS_FIRST + X86_TLS_COUNT) {
        return -22; /* EINVAL */
    }

    uint64_t descriptor = 0;
    if (!empty) {
        uint64_t base = user.base;
        uint64_t limit = user.limit;
        uint64_t access =
            0xf1 | ((user.flags & 2) << 1) | ((user.flags & 8) == 0 ? 2 : 0);
        uint64_t flags =
            4 | ((user.flags & 0x10) >> 1) | ((user.flags & 0x40) >> 6);
        descriptor = (limit & 0xffff) | ((base & 0xffffff) << 16) |
                     (access << 40) | ((limit & 0xf0000) << 32) |
                     (flags << 52) | ((base & 0xff000000) << 32);
    }
    uint16_t selector = (uint16_t)(entry * 8 + 3);
    uint16_t next = empty ? 0 : selector;
    uint64_t irq = arch_irq_save();
    descriptors[entry - X86_TLS_FIRST] = descriptor;
    arch_cpu_current()->arch.gdt[entry] = descriptor;
    if (read_ds() == selector)
        __asm__ volatile("movw %0, %%ds" : : "r"(next) : "memory");
    if (read_es() == selector)
        __asm__ volatile("movw %0, %%es" : : "r"(next) : "memory");
    if (read_fs() == selector)
        __asm__ volatile("movw %0, %%fs" : : "r"(next) : "memory");
    if (read_gs() == selector)
        __asm__ volatile("swapgs\n\tmovw %0, %%gs\n\tswapgs"
                         :
                         : "r"(next)
                         : "memory");
    arch_irq_restore(irq);
    return 0;
}

int arch_thread_set_tls(struct thread *thread, uint64_t pointer) {
    if (pointer >= USER_LIMIT)
        return AETHER_INVALID;
    thread->registers.tls = pointer;
    if (read_fs() != 0)
        __asm__ volatile("movw %0, %%fs" : : "r"((uint16_t)0) : "memory");
    x86_fs_base_write(pointer);
    return AETHER_OK;
}

int64_t arch_thread_pointer(struct thread *thread, uint32_t operation,
                            uint64_t pointer) {
    if (operation == AETHER_THREAD_READ_TLS)
        return (int64_t)x86_fs_base();
    if (operation == AETHER_THREAD_WRITE_TLS)
        return arch_thread_set_tls(thread, pointer);
    if (operation == AETHER_THREAD_READ_AUX)
        return (int64_t)x86_user_gs_base();
    if (operation != AETHER_THREAD_WRITE_AUX || pointer >= USER_LIMIT)
        return AETHER_INVALID;
    thread->registers.general[15] = pointer;
    x86_user_gs_base_write(pointer);
    return AETHER_OK;
}

void arch_frame_result(struct arch_frame *frame, int result) {
    frame->rax = (uint64_t)(int64_t)result;
}

uintptr_t arch_boot_stack_top(void) {
    extern char _boot_stack_top[];
    return (uintptr_t)_boot_stack_top;
}

static void io_bitmap_update(uint8_t *bitmap, uint32_t base, uint32_t length,
                             bool deny) {
    uint32_t end = base + length;
    while (base < end && (base & 7U) != 0) {
        uint8_t bit = (uint8_t)(1U << (base & 7U));
        if (deny)
            bitmap[base / 8] |= bit;
        else
            bitmap[base / 8] &= (uint8_t)~bit;
        ++base;
    }
    uint32_t bytes = (end - base) / 8;
    if (bytes != 0) {
        memset(bitmap + base / 8, deny ? 0xff : 0, bytes);
        base += bytes * 8;
    }
    while (base < end) {
        uint8_t bit = (uint8_t)(1U << (base & 7U));
        if (deny)
            bitmap[base / 8] |= bit;
        else
            bitmap[base / 8] &= (uint8_t)~bit;
        ++base;
    }
}

void arch_thread_activate(struct thread *thread) {
    struct cpu *current = arch_cpu_current();
    struct arch_cpu *cpu = &current->arch;
    /* The stack the next entry into the kernel is taken on: the thread's own
       while it runs, this processor's while its idle flow does. */
    uintptr_t top =
        thread != NULL ? thread->arch.stack_top : cpu->idle_stack_top;
    current->stack_top = top;
    memcpy(cpu->tss + 4, &top, sizeof(top));
    uint8_t *bitmap = cpu->tss + X86_TSS_FIXED_SIZE;
    for (size_t index = 0; index < cpu->active_io_count; ++index)
        io_bitmap_update(bitmap, cpu->active_io[index].base,
                         cpu->active_io[index].length, true);
    cpu->active_io_count = 0;
    /* An interrupt from userspace leaves SS null. On AMD, SYSRET changes the
     * selector but keeps the cached descriptor and can leave it unusable. */
    uint16_t ss;
    __asm__ volatile("movw %%ss, %0" : "=r"(ss));
    if (ss != X86_KERNEL_DS)
        __asm__ volatile("movw %0, %%ss"
                         :
                         : "r"((uint16_t)X86_KERNEL_DS)
                         : "memory");
    if (thread == NULL) {
        cpu->fp_owner = NULL;
        x86_cpu_set_ts();
        return;
    }
    for (size_t index = 0; index < thread->arch.io_count; ++index) {
        const struct arch_io_permission *permission = &thread->arch.io[index];
        io_bitmap_update(bitmap, permission->base, permission->length, false);
        cpu->active_io[index].base = permission->base;
        cpu->active_io[index].length = permission->length;
    }
    cpu->active_io_count = thread->arch.io_count;
    memcpy(cpu->gdt + X86_TLS_FIRST, thread->arch.tls_descriptors,
           sizeof(thread->arch.tls_descriptors));
    restore_segments(thread);
    /* User XSAVE must see the incoming thread's state on its first
     * instruction. Some virtual CPUs omit the task-switched exception. */
    if (cpu->fp_owner != thread)
        arch_thread_fp_load(thread);
}

void arch_thread_destroy(struct thread *thread) {
    for (size_t index = 0; index < thread->arch.io_count; ++index)
        resource_put(&thread->arch.io[index].capability->resource);
    thread->arch.io_count = 0;
    if (thread->arch.stack_allocation != NULL)
        (void)page_free(thread->arch.stack_allocation);
    thread->arch.stack_allocation = NULL;
}

int arch_thread_io_access(struct thread *thread, struct memory *memory,
                          uint32_t base, uint32_t length, bool enable) {
    if (thread == NULL || memory == NULL || length == 0 || base >= 65536 ||
        length > 65536 - base)
        return AETHER_INVALID;
    size_t index = 0;
    while (index < thread->arch.io_count &&
           thread->arch.io[index].capability != memory)
        ++index;
    if (enable) {
        if (index != thread->arch.io_count)
            return AETHER_OK;
        if (thread->arch.io_count == ARCH_IO_PERMISSION_LIMIT)
            return AETHER_LIMIT;
        if (!resource_get(&memory->resource))
            return AETHER_CLOSED;
        thread->arch.io[thread->arch.io_count++] =
            (struct arch_io_permission){memory, base, length};
    } else {
        if (index == thread->arch.io_count)
            return AETHER_NOT_FOUND;
        struct memory *held = thread->arch.io[index].capability;
        thread->arch.io[index] = thread->arch.io[--thread->arch.io_count];
        resource_put(&held->resource);
    }
    arch_thread_activate(thread);
    return AETHER_OK;
}
