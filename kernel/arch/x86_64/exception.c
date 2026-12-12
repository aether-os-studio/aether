#include <arch/mmu.h>
#include <arch/platform.h>
#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/scheduler.h>
#include <kernel/syscall.h>
#include <kernel/thread.h>
#include <aether/interrupt.h>
#include <aether/syscall.h>

#define TIMER_VECTOR 0x40
#define IPI_BASE 0x41
#define SPURIOUS_VECTOR 0xff
#define I386_SET_THREAD_AREA 243

static bool user_frame(const struct arch_frame *frame) {
    return (frame->code & 3) == 3;
}

static bool deliver_fault(struct arch_frame *frame, uint64_t address,
                          int status) {
    struct thread *thread = thread_current();
    if (thread->fault_entry == 0 || thread->interrupt_gate == 0 ||
        status == AETHER_NO_MEMORY)
        return false;
    struct address_space *space = thread_address_space(thread);
    struct aether_registers saved, entry;
    struct aether_interrupt_gate gate;
    uint64_t flags = arch_irq_save();
    arch_irq_enable();
    int result =
        address_space_read(space, &gate, thread->interrupt_gate, sizeof(gate));
    arch_irq_restore(flags);
    /* A fault while the library owns this thread's signal session cannot
     * start a second transaction on that session. */
    if (result != AETHER_OK || gate.disabled != 0)
        return false;

    arch_thread_state_save(thread);
    arch_thread_frame_load(thread, &saved);
    entry = saved;
    if (thread->fault_stack_size != 0 &&
        (saved.stack < thread->fault_stack ||
         saved.stack - thread->fault_stack >= thread->fault_stack_size))
        entry.stack = thread->fault_stack + thread->fault_stack_size;
    uint64_t saved_address;
    if (!arch_thread_interrupt(&entry, thread->fault_entry, &saved_address) ||
        (thread->fault_stack_size != 0 && entry.stack < thread->fault_stack))
        return false;
    arch_thread_interrupt_segment(thread, &entry);
    entry.general[4] = (frame->vector << 32) | frame->error;
    entry.general[3] = address;
    entry.general[2] = (uint64_t)(int64_t)status;
    /* RCX is the fourth argument in the System V calling convention. */
    flags = arch_irq_save();
    arch_irq_enable();
    result = address_space_write(space, saved_address, &saved, sizeof(saved));
    if (result == AETHER_OK) {
        gate.disabled = 1;
        result = address_space_write(space, thread->interrupt_gate, &gate,
                                     sizeof(gate));
    }
    arch_irq_restore(flags);
    if (result != AETHER_OK)
        return false;
    arch_thread_frame_store(thread, &entry);
    arch_thread_state_restore(thread);
    return true;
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
    if (LIKELY(vector == X86_SYSCALL_FRAME && user_frame(frame) &&
               thread_current() != NULL)) {
        if (!syscall_is_native(frame->rax)) {
            const uint64_t arguments[6] = {frame->rdi, frame->rsi, frame->rdx,
                                           frame->r10, frame->r8,  frame->r9};
            int64_t result;
            if (program_seccomp_apply(thread_current(), (uint32_t)frame->rax,
                                      arguments, UINT32_C(0xc000003e),
                                      frame->pc, &result)) {
                frame->rax = (uint64_t)result;
            } else {
                uint64_t gateway = program_syscall_gateway(thread_current());
                if (gateway != 0) {
                    /* SYSCALL already leaves the return PC in RCX and user
                     * flags in R11. */
                    frame->pc = gateway;
                    /* SYSRET would replace RCX with the gate PC, losing the
                     * original syscall return address. IRET keeps RCX/R11
                     * intact. */
                    frame->vector = 0;
                } else {
                    frame->rax = (uint64_t)-38; /* ENOSYS. */
                }
            }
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
    if (vector == X86_COMPAT_SYSCALL && user_frame(frame)) {
        arch_frame_result(
            frame,
            (uint32_t)frame->rax == I386_SET_THREAD_AREA
                ? arch_thread_set_area(thread_current(), (uint32_t)frame->rbx)
                : -38); /* ENOSYS */
        scheduler_exception(frame);
        return;
    }
    if (vector == TIMER_VECTOR) {
        arch_timer_interrupt();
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
        if (!deliver_fault(frame, fault_address, demanded))
            thread_fault_current(((uint64_t)vector << 32) | frame->error,
                                 fault_address, frame->pc, demanded);
        scheduler_exception(frame);
        return;
    }
    log_printf(LOG_ERROR, "exception vector=%u pc=%lx error=%lx address=%lx",
               vector, frame->pc, frame->error, fault_address);
    kernel_fatal("unhandled privileged exception");
}
