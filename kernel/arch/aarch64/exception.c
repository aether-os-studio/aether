#include <arch/aarch64.h>
#include <arch/mmu.h>
#include <arch/thread.h>
#include <kernel/address_space.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/syscall.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

#define KIND_KERNEL_SYNC 0
#define KIND_KERNEL_IRQ 1
#define KIND_USER_SYNC 2
#define KIND_USER_IRQ 3

#define EC_SVC64 0x15U
#define EC_INSTRUCTION_ABORT_LOWER 0x20U
#define EC_DATA_ABORT_LOWER 0x24U
#define EC_DATA_ABORT 0x25U
#define ESR_WRITE (UINT64_C(1) << 6)
#define ESR_CACHE_MAINTENANCE (UINT64_C(1) << 8)
/* Top-byte-ignore leaves the tag in FAR; the address is below it. */
#define USER_ADDRESS_MASK UINT64_C(0x00ffffffffffffff)

_Static_assert(sizeof(struct arch_frame) == 304, "trap frame size");
_Static_assert(offsetof(struct arch_frame, pc) == 256, "trap PC offset");
_Static_assert(offsetof(struct arch_frame, tls) == 288, "trap TLS offset");

static void handle_interrupts(void) {
    uint32_t timer = aarch64_timer_interrupt();
    for (;;) {
        uint32_t acknowledged = aarch64_gic_acknowledge();
        uint32_t interrupt = acknowledged & 0x3ffU;
        if (interrupt >= GIC_SPURIOUS)
            return;
        if (interrupt == timer) {
            arch_timer_rearm();
            scheduler_tick();
            atomic_fetch_add_explicit(&arch_cpu_current()->timer_ticks, 1,
                                      memory_order_relaxed);
        } else if (interrupt < 16) {
            unsigned int pending = atomic_exchange_explicit(
                &arch_cpu_current()->arch.ipi_pending, 0, memory_order_acquire);
            aarch64_gic_end(acknowledged);
            for (unsigned int kind = 0; kind <= IPI_STOP; ++kind)
                if ((pending & (1U << kind)) != 0)
                    cpu_handle_ipi(kind);
            continue;
        } else {
            log_printf(LOG_WARN, "unexpected interrupt %u", interrupt);
        }
        aarch64_gic_end(acknowledged);
    }
}

static bool syscall_gateway_enter(struct arch_frame *frame, uint64_t gateway) {
    struct aether_registers saved = {0};
    uint64_t stack = frame->sp;
    if (stack < PAGE_SIZE + sizeof(saved) + AETHER_VECTOR_STATE_ALIGNMENT ||
        stack > USER_LIMIT)
        return false;
    uint64_t address =
        ALIGN_DOWN(stack - sizeof(saved), AETHER_VECTOR_STATE_ALIGNMENT);
    struct thread *thread = thread_current();
    arch_thread_state_save(thread);
    arch_thread_frame_load(thread, &saved);
    if (address_space_write(thread_address_space(thread), address, &saved,
                            sizeof(saved)) != AETHER_OK)
        return false;
    /* FP state stays live; only the gateway's C arguments change. */
    frame->registers[30] = 0;
    frame->registers[0] = address;
    frame->sp = address;
    frame->pc = gateway;
    return true;
}

static void system_call(struct arch_frame *frame) {
    uint64_t number = frame->registers[8];
    if (syscall_is_native(number)) {
        number &= ~(uint64_t)AETHER_NATIVE_SYSCALL_TAG;
        frame->registers[0] =
            (uint64_t)syscall_dispatch(number, &frame->registers[0]);
        return;
    }
    uint64_t gateway = program_syscall_gateway(thread_current());
    uint64_t arguments[6];
    for (size_t index = 0; index < ARRAY_SIZE(arguments); ++index)
        arguments[index] = frame->registers[index];
    int64_t result;
    if (program_seccomp_apply(thread_current(), (uint32_t)number, arguments,
                              UINT32_C(0xc00000b7), frame->pc, &result)) {
        frame->registers[0] = (uint64_t)result;
    } else if (gateway == 0) {
        frame->registers[0] = (uint64_t)-38;
    } else if (!syscall_gateway_enter(frame, gateway)) {
        thread_fault_current(frame->syndrome, frame->sp, frame->pc,
                             AETHER_FAULT);
    }
}

static void user_abort(struct arch_frame *frame, unsigned int class) {
    uint64_t status = frame->syndrome & 0x3f;
    uint64_t address = frame->fault_address & USER_ADDRESS_MASK;
    /* Translation, access flag and permission faults, at any level. */
    if (status < 0x04 || status > 0x0f) {
        thread_fault_current(frame->syndrome, address, frame->pc, AETHER_FAULT);
        return;
    }
    uint32_t access = AETHER_PROT_READ;
    if (class == EC_INSTRUCTION_ABORT_LOWER)
        access = AETHER_PROT_EXECUTE;
    else if ((frame->syndrome & ESR_WRITE) != 0 &&
             (frame->syndrome & ESR_CACHE_MAINTENANCE) == 0)
        access = AETHER_PROT_WRITE;
    bool parked = false;
    int demanded = address_space_demand(thread_address_space(thread_current()),
                                        address, true, access, &parked);
    if (demanded == AETHER_OK) {
        /* A read-only entry may still be cached for this address. */
        __asm__ volatile(
            "dsb ishst\ntlbi vaae1, %0\ndsb nsh\nisb" ::"r"(address >> 12)
            : "memory");
        return;
    }
    if (!parked)
        thread_fault_current(frame->syndrome, address, frame->pc, demanded);
}

void arch_exception(struct arch_frame *frame, uint64_t kind) {
    unsigned int class = (unsigned int)(frame->syndrome >> 26) & 0x3fU;
    if (kind == KIND_KERNEL_IRQ) {
        handle_interrupts();
        return;
    }
    if (kind == KIND_USER_IRQ) {
        handle_interrupts();
        scheduler_exception(frame);
        return;
    }
    if (kind == KIND_USER_SYNC && thread_current() != NULL) {
        if (class == EC_SVC64)
            system_call(frame);
        else if (class == EC_DATA_ABORT_LOWER ||
                 class == EC_INSTRUCTION_ABORT_LOWER)
            user_abort(frame, class);
        else
            thread_fault_current(frame->syndrome, frame->fault_address,
                                 frame->pc, AETHER_FAULT);
        scheduler_exception(frame);
        return;
    }
    if (kind == KIND_KERNEL_SYNC && class == EC_DATA_ABORT &&
        arch_exception_fixup(frame))
        return;
    log_printf(LOG_ERROR,
               "exception kind=%llu pc=%llx esr=%llx far=%llx sp=%llx lr=%llx",
               (unsigned long long)kind, (unsigned long long)frame->pc,
               (unsigned long long)frame->syndrome,
               (unsigned long long)frame->fault_address,
               (unsigned long long)frame->sp,
               (unsigned long long)frame->registers[30]);
    kernel_fatal("unhandled privileged exception");
}
