#include <arch/platform.h>
#include <arch/mmu.h>
#include <kernel/address_space.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/thread.h>
#include <kernel/syscall.h>
#include <arch/thread.h>
#include <aether/syscall.h>

_Static_assert(sizeof(struct arch_frame) == 288, "trap frame size");
_Static_assert(offsetof(struct arch_frame, pc) == 256, "trap PC offset");

static bool syscall_gateway_enter(struct arch_frame *frame, uint64_t gateway) {
    struct aether_registers saved = {0};
    uint64_t stack = frame->registers[2];
    if (stack < PAGE_SIZE + sizeof(saved) + AETHER_VECTOR_STATE_ALIGNMENT ||
        stack > USER_LIMIT)
        return false;
    uint64_t address =
        ALIGN_DOWN(stack - sizeof(saved), AETHER_VECTOR_STATE_ALIGNMENT);
    struct thread *thread = thread_current();
    arch_thread_state_save(thread);
    arch_thread_frame_load(thread, &saved);
    if (address_space_write(thread_address_space(thread_current()), address,
                            &saved, sizeof(saved)) != AETHER_OK)
        return false;
    /* Keep FP state live until the gateway uses it; only its C arguments
     * change. */
    frame->registers[1] = 0;
    frame->registers[2] = address;
    frame->registers[10] = address;
    frame->pc = gateway;
    return true;
}

void arch_exception(struct arch_frame *frame, uint64_t unused) {
    (void)unused;
    bool user = (frame->status & UINT64_C(0x100)) == 0;
    uint64_t cause = frame->cause & ~(UINT64_C(1) << 63);
    if ((frame->cause >> 63) != 0) {
        if (cause == 5) {
            arch_timer_rearm();
            scheduler_tick();
            atomic_fetch_add_explicit(&arch_cpu_current()->timer_ticks, 1,
                                      memory_order_relaxed);
        } else if (cause == 1) {
            __asm__ volatile("csrci sip, 2" ::: "memory");
            unsigned int pending = atomic_exchange_explicit(
                &arch_cpu_current()->arch.ipi_pending, 0, memory_order_acquire);
            for (unsigned int kind = 0; kind <= IPI_STOP; ++kind)
                if ((pending & (1U << kind)) != 0)
                    cpu_handle_ipi(kind);
        } else {
            kernel_fatal("unhandled supervisor interrupt");
        }
        if (user)
            scheduler_exception(frame);
        return;
    }
    if (user && thread_current() != NULL) {
        bool parked = false;
        if (cause == 8) {
            frame->pc += 4;
            uint64_t number = frame->registers[17];
            if (!syscall_is_native(number)) {
                uint64_t arguments[6];
                for (size_t index = 0; index < ARRAY_SIZE(arguments); ++index)
                    arguments[index] = frame->registers[10 + index];
                int64_t result;
                if (program_seccomp_apply(thread_current(), (uint32_t)number,
                                          arguments, UINT32_C(0xc00000f3),
                                          frame->pc, &result)) {
                    frame->registers[10] = (uint64_t)result;
                } else {
                    uint64_t gateway =
                        program_syscall_gateway(thread_current());
                    if (gateway != 0) {
                        if (!syscall_gateway_enter(frame, gateway))
                            thread_fault_current(frame->cause,
                                                 frame->registers[2], frame->pc,
                                                 AETHER_FAULT);
                    } else {
                        frame->registers[10] = (uint64_t)-38;
                    }
                }
            } else {
                number &= ~(uint64_t)AETHER_NATIVE_SYSCALL_TAG;
                uint64_t tls = frame->registers[10];
                bool set_pointer = number == AETHER_SYS_THREAD_POINTER &&
                                   tls == AETHER_THREAD_WRITE_TLS;
                if (set_pointer)
                    tls = frame->registers[11];
                frame->registers[10] =
                    (uint64_t)syscall_dispatch(number, &frame->registers[10]);
                if ((number == AETHER_SYS_THREAD_SET_TLS || set_pointer) &&
                    frame->registers[10] == AETHER_OK)
                    frame->registers[4] = tls;
            }
        } else if (cause == 12 || cause == 13 || cause == 15) {
            int demanded =
                address_space_demand(thread_address_space(thread_current()),
                                     frame->fault_address, true,
                                     cause == 12   ? AETHER_PROT_EXECUTE
                                     : cause == 15 ? AETHER_PROT_WRITE
                                                   : AETHER_PROT_READ,
                                     &parked);
            if (demanded == AETHER_OK) {
                /* RISC-V implementations may cache invalid translations. */
                arch_user_invalidate_cpu();
                return;
            }
            if (!parked)
                thread_fault_current(frame->cause, frame->fault_address,
                                     frame->pc, demanded);
        }
        scheduler_exception(frame);
        return;
    }
    if ((cause == 12 || cause == 13 || cause == 15) &&
        arch_exception_fixup(frame))
        return;
    log_printf(LOG_ERROR, "exception pc=%lx cause=%lx address=%lx", frame->pc,
               frame->cause, frame->fault_address);
    kernel_fatal("unhandled privileged exception");
}
