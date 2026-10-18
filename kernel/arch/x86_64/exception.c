#include <arch/mmu.h>
#include <arch/platform.h>
#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/scheduler.h>
#include <kernel/syscall.h>
#include <kernel/thread.h>
#include <aether/syscall.h>

#define TIMER_VECTOR 0x40
#define IPI_BASE 0x41
#define SYSCALL_VECTOR 0x80
#define SPURIOUS_VECTOR 0xff

static bool user_frame(const struct arch_frame *frame) {
    return (frame->code & 3) == 3;
}

void arch_exception(struct arch_frame *frame) {
    uint32_t vector = (uint32_t)frame->vector;
    uint64_t fault_address = 0;
    if (vector == 7) {
        struct thread *thread = thread_current();
        if (!user_frame(frame) || thread == NULL) {
            log_printf(LOG_ERROR, "device-not-available exception in kernel");
            kernel_fatal("unhandled privileged exception");
        }
        arch_thread_fp_load(thread);
        return;
    }
    if (UNLIKELY(vector == 14))
        __asm__ volatile("movq %%cr2, %0" : "=r"(fault_address));
    if (LIKELY(vector == SYSCALL_VECTOR && user_frame(frame) &&
               thread_current() != NULL)) {
        if ((frame->rax & ~UINT64_C(0xffff)) != AETHER_NATIVE_SYSCALL_TAG) {
            uint64_t gateway = program_linux_gateway(thread_current());
            if (gateway != 0) {
                /* SYSCALL already leaves the return PC in RCX and user flags in
                 * R11. */
                frame->pc = gateway;
                /* SYSRET would replace RCX with the gate PC, losing the
                 * original Linux return address. IRET keeps RCX/R11 intact. */
                frame->vector = 0x81;
            } else
                frame->rax = (uint64_t)-38; /* Linux ENOSYS. */
            scheduler_exception(frame);
            return;
        }
        const uint64_t arguments[6] = {frame->rdi, frame->rsi, frame->rdx,
                                       frame->r10, frame->r8,  frame->r9};
        frame->rax = (uint64_t)syscall_dispatch(
            frame->rax & ~(uint64_t)AETHER_NATIVE_SYSCALL_TAG, arguments);
        scheduler_exception(frame);
        return;
    }
    if (vector == TIMER_VECTOR) {
        arch_timer_rearm();
        atomic_fetch_add_explicit(&arch_cpu_current()->timer_ticks, 1,
                                  memory_order_relaxed);
        scheduler_tick();
        arch_interrupt_end(vector);
        if (user_frame(frame))
            scheduler_exception(frame);
        return;
    }
    if (vector >= IPI_BASE && vector <= IPI_BASE + IPI_STOP) {
        arch_interrupt_end(vector);
        cpu_handle_ipi(vector - IPI_BASE);
        if (user_frame(frame))
            scheduler_exception(frame);
        return;
    }
    if (vector == SPURIOUS_VECTOR)
        return;
    if (vector >= 32) {
        arch_interrupt_disable(vector);
        arch_interrupt_end(vector);
        log_printf(LOG_WARN, "disabled unhandled interrupt %u", vector);
        return;
    }
    if (vector == 14 && !user_frame(frame) && arch_exception_fixup(frame))
        return;
    /* A page that has never been touched is a page that is not there: the
     * mapping is recorded and the object it names has no page yet, so the first
     * access to it is a fault. */
    /* What a thread that dies here died of: the fault it took, unless the page
     * it wanted could not be made for want of memory to make it with. */
    int demanded = AETHER_FAULT;
    if (vector == 14 && user_frame(frame) && thread_current() != NULL) {
        /* Mapping locks can be held by a CPU waiting for our TLB IPI. */
        arch_irq_enable();
        /* Bit 0 of the error code is the page's presence, bit 1 the write and
         * bit 4 the instruction fetch; a fault that is none of those is still
         * the fault it always was. */
        uint32_t needed = AETHER_PROT_READ;
        if ((frame->error & 2) != 0)
            needed |= AETHER_PROT_WRITE;
        if ((frame->error & 16) != 0)
            needed |= AETHER_PROT_EXECUTE;
        bool parked = false;
        demanded = address_space_demand(thread_address_space(thread_current()),
                                        fault_address, (frame->error & 1) == 0,
                                        needed, &parked);
        if (demanded == AETHER_OK)
            return;
        if (parked) {
            /* The page belongs to a pager and is on its way: giving the
             * processor up here is what parks this thread, and the instruction
             * that faulted runs again when the page arrives. */
            scheduler_exception(frame);
            return;
        }
    }
    if (user_frame(frame) && thread_current() != NULL) {
        thread_fault_current(((uint64_t)vector << 32) | frame->error,
                             fault_address, frame->pc, demanded);
        scheduler_exception(frame);
        return;
    }
    log_printf(LOG_ERROR, "exception vector=%u pc=%lx error=%lx address=%lx",
               vector, frame->pc, frame->error, fault_address);
    kernel_fatal("unhandled privileged exception");
}
