#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/memory.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

#define USER_FLAGS UINT64_C(0x0000000000000cd5)
#define USER_STATUS (UINT64_C(0x202))
#define IA32_FS_BASE UINT32_C(0xc0000100)
#define USER_RED_ZONE_SIZE UINT64_C(128)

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

extern void x86_enter_frame(struct arch_frame *frame) __attribute__((noreturn));
extern void x86_idle_resume(void);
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
    return canonical_user(registers->pc) &&
           registers->stack >= PAGE_SIZE + 16 &&
           registers->stack <= USER_LIMIT && (registers->stack & 7) == 0 &&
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
    registers->general[5] = *saved_address;
    return true;
}

void arch_thread_initialize(struct aether_registers *registers,
                            const struct aether_thread_options *options) {
    registers->pc = options->entry;
    registers->stack = options->stack;
    registers->general[5] = options->argument;
    registers->tls = options->tls < USER_LIMIT ? options->tls : 0;
    memcpy(registers->vectors, initial_extended_state,
           sizeof(initial_extended_state));
}

void arch_thread_cpu_init(void) {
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
    frame->code = 0x23;
    frame->status = (registers->flags & USER_FLAGS) | USER_STATUS;
    frame->stack = registers->stack;
    frame->segment = 0x1b;
    frame->vector =
        (registers->pc < USER_LIMIT && registers->general[2] == registers->pc &&
         registers->general[10] ==
             ((registers->flags & USER_FLAGS) | USER_STATUS))
            ? 0x80
            : 0;
}

/* The thread's segment base, moved as an instruction rather than an MSR. */
void arch_thread_save(struct aether_registers *registers,
                      const struct arch_frame *frame) {
    frame_to_registers(registers, frame);
    registers->tls = x86_fs_base();
    registers->general[15] = x86_user_gs_base();
    vector_state_save(registers);
}

void arch_thread_restore(const struct aether_registers *registers,
                         struct arch_frame *frame) {
    registers_to_frame(registers, frame);
    x86_fs_base_write(registers->tls);
    x86_user_gs_base_write(registers->general[15]);
    vector_state_restore(registers);
}

void arch_thread_idle_frame(struct arch_frame *frame) {
    memset(frame, 0, sizeof(*frame));
    frame->pc = (uintptr_t)x86_idle_resume;
    frame->code = 8;
    frame->status = 2;
}

void arch_thread_result(struct aether_registers *registers, int result) {
    registers->general[0] = (uint64_t)(int64_t)result;
}

int arch_thread_set_tls(struct thread *thread, uint64_t pointer) {
    if (pointer >= USER_LIMIT)
        return AETHER_INVALID;
    thread->registers.tls = pointer;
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

NORETURN void arch_thread_enter(const struct aether_registers *registers) {
    struct arch_frame frame = {0};
    arch_thread_restore(registers, &frame);
    x86_enter_frame(&frame);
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
    struct arch_cpu *cpu = &arch_cpu_current()->arch;
    uint8_t *bitmap = cpu->tss + X86_TSS_FIXED_SIZE;
    for (size_t index = 0; index < cpu->active_io_count; ++index)
        io_bitmap_update(bitmap, cpu->active_io[index].base,
                         cpu->active_io[index].length, true);
    cpu->active_io_count = 0;
    if (thread == NULL)
        return;
    for (size_t index = 0; index < thread->arch.io_count; ++index) {
        const struct arch_io_permission *permission = &thread->arch.io[index];
        io_bitmap_update(bitmap, permission->base, permission->length, false);
        cpu->active_io[index].base = permission->base;
        cpu->active_io[index].length = permission->length;
    }
    cpu->active_io_count = thread->arch.io_count;
}

void arch_thread_destroy(struct thread *thread) {
    for (size_t index = 0; index < thread->arch.io_count; ++index)
        resource_put(&thread->arch.io[index].capability->resource);
    thread->arch.io_count = 0;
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
