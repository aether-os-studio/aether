// SPDX-License-Identifier: GPL-2.0-only

#include "aetherVirtualMemory.hpp"
#include "asm/macroAssembler.hpp"
#include "code/codeCache.hpp"
#include "code/nativeInst.hpp"
#include "code/nmethod.hpp"
#include "interpreter/interpreter.hpp"
#include "prims/jniFastGetField.hpp"
#include "runtime/frame.inline.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/os.hpp"
#include "runtime/osThread.hpp"
#include "runtime/safefetch.hpp"
#include "runtime/safepointMechanism.hpp"
#include "runtime/sharedRuntime.hpp"
#include "runtime/stackOverflow.hpp"
#include "runtime/thread.hpp"
#include "runtime/vm_version.hpp"
#include "utilities/vmError.hpp"

extern "C" {
#include <aether/syscall.h>

extern const unsigned char _SafeFetch32_fault[], _SafeFetch32_continuation[];
extern const unsigned char _SafeFetchN_fault[], _SafeFetchN_continuation[];
}

enum X86Exception {
    DivideError = 0,
    InvalidOpcode = 6,
    GeneralProtection = 13,
    PageFault = 14
};

bool handle_safefetch(int vector, address pc, void *context) {
    if (vector != PageFault && vector != GeneralProtection)
        return false;
    auto *registers = static_cast<aether_registers *>(context);
    if (pc == _SafeFetch32_fault) {
        registers->pc = reinterpret_cast<uintptr_t>(_SafeFetch32_continuation);
        return true;
    }
    if (pc == _SafeFetchN_fault) {
        registers->pc = reinterpret_cast<uintptr_t>(_SafeFetchN_continuation);
        return true;
    }
    return false;
}

static bool
reserve_stack_for_annotated_method(JavaThread *thread, address pc,
                                   const aether_registers *registers) {
    frame caller;
    if (Interpreter::contains(pc)) {
        caller = os::fetch_frame_from_context(registers);
        if (!caller.is_first_java_frame())
            caller = caller.java_sender();
    } else {
        CodeBlob *blob = CodeCache::find_blob(pc);
        if (blob == nullptr || !blob->is_nmethod() ||
            blob->is_frame_complete_at(pc))
            return false;
        caller = os::fetch_compiled_frame_from_context(registers);
        if (!caller.is_java_frame() && !caller.is_first_frame())
            caller = caller.java_sender();
    }
    if (!caller.is_java_frame())
        return false;
    frame activation =
        SharedRuntime::look_for_reserved_stack_annotated_method(thread, caller);
    if (activation.sp() == nullptr)
        return false;
    StackOverflow *overflow = thread->stack_overflow_state();
    overflow->disable_stack_reserved_zone();
    intptr_t *sp =
        activation.is_interpreted_frame()
            ? activation.fp() + frame::interpreter_frame_initial_sp_offset
            : activation.unextended_sp();
    overflow->set_reserved_stack_activation(reinterpret_cast<address>(sp));
    return true;
}

static address stack_fault(JavaThread *thread, address fault, address pc,
                           const aether_registers *registers) {
    StackOverflow *overflow = thread->stack_overflow_state();
    if (overflow->in_stack_red_zone(fault)) {
        overflow->disable_stack_red_zone();
        return nullptr;
    }
    if (!overflow->in_stack_yellow_reserved_zone(fault))
        return nullptr;
    const bool in_java = thread->thread_state() == _thread_in_Java;
    if (in_java && !thread->is_vthread_mounted() &&
        overflow->in_stack_reserved_zone(fault) &&
        reserve_stack_for_annotated_method(thread, pc, registers))
        return pc;
    overflow->disable_stack_yellow_reserved_zone();
    return in_java ? SharedRuntime::continuation_for_implicit_exception(
                         thread, pc, SharedRuntime::STACK_OVERFLOW)
                   : pc;
}

static address fault_continuation(Thread *thread, int vector, uint32_t error,
                                  address fault, address pc,
                                  const aether_registers *registers) {
    if (vector == PageFault) {
        if (VM_Version::is_cpuinfo_segv_addr(pc))
            return VM_Version::cpuinfo_cont_addr();
        if (VM_Version::is_cpuinfo_segv_addr_apx(pc)) {
            VM_Version::clear_apx_test_state();
            return VM_Version::cpuinfo_cont_addr_apx();
        }
    }
    if (!thread->is_Java_thread())
        return nullptr;
    JavaThread *java_thread = JavaThread::cast(thread);
    if (vector == PageFault && java_thread->is_in_full_stack(fault))
        return stack_fault(java_thread, fault, pc, registers);
    if (java_thread->thread_state() == _thread_in_Java) {
        if (vector == DivideError)
            return SharedRuntime::continuation_for_implicit_exception(
                java_thread, pc, SharedRuntime::IMPLICIT_DIVIDE_BY_ZERO);
        // Bit 4 of a page fault error denotes an instruction fetch.
        if (vector == PageFault && (error & 16) == 0) {
            if (SafepointMechanism::is_poll_address(fault))
                return SharedRuntime::get_poll_stub(pc);
            if (MacroAssembler::uses_implicit_null_check(fault))
                return SharedRuntime::continuation_for_implicit_exception(
                    java_thread, pc, SharedRuntime::IMPLICIT_NULL);
        }
    }
    if (vector == PageFault) {
        address slow = JNI_FastGetField::find_slowcase_pc(pc);
        if (slow != reinterpret_cast<address>(UINTPTR_MAX))
            return slow;
    }
    return nullptr;
}

[[noreturn]] static void restore(Thread *thread,
                                 const aether_registers *registers) {
    __atomic_store_n(&thread->osthread()->interrupt_gate()->disabled, 0,
                     __ATOMIC_RELEASE);
    aether_context_restore(registers);
    aether_program_exit(AETHER_FAULT);
}

static void handle_interrupt(aether_registers *registers) {
    restore(Thread::current(), registers);
}

static void handle_fault(aether_registers *registers, uint64_t syndrome,
                         uintptr_t fault, int64_t status) {
    Thread *thread = Thread::current();
    const int vector = static_cast<int>(syndrome >> 32);
    address pc = reinterpret_cast<address>(registers->pc);
    if (handle_safefetch(vector, pc, registers))
        restore(thread, registers);
    // A compiled return site can be patched while its callee is running.
    // Preserve the original return PC for the deoptimizer, including MH calls.
    if (vector == InvalidOpcode && thread->is_Java_thread()) {
        CodeBlob *blob = CodeCache::find_blob(pc);
        if (blob && blob->is_nmethod() &&
            NativeDeoptInstruction::is_deopt_at(pc)) {
            nmethod *method = blob->as_nmethod();
            frame caller = os::fetch_frame_from_context(registers);
            method->set_original_pc(&caller, pc);
            address target = method->is_method_handle_return(pc)
                                 ? method->deopt_mh_handler_begin()
                                 : method->deopt_handler_begin();
            registers->pc = reinterpret_cast<uintptr_t>(target);
            restore(thread, registers);
        }
    }
    address continuation =
        fault_continuation(thread, vector, static_cast<uint32_t>(syndrome),
                           reinterpret_cast<address>(fault), pc, registers);
    if (continuation != nullptr) {
        if (thread->is_Java_thread())
            JavaThread::cast(thread)->set_saved_exception_pc(pc);
        registers->pc = reinterpret_cast<uintptr_t>(continuation);
        restore(thread, registers);
    }
    VMError::report_and_die(
        thread, static_cast<unsigned int>(vector), pc, nullptr, registers,
        "Aether exception at " INTPTR_FORMAT ", status " INT64_FORMAT, fault,
        status);
}

bool OSThread::install_fault_handler(size_t stack_size) {
    assert(_fault_stack == nullptr, "handler already installed");
    char *stack = AetherVirtualMemory::reserve(stack_size);
    if (stack == nullptr)
        return false;
    if (AetherVirtualMemory::commit(stack, stack_size, false) != AETHER_OK) {
        AetherVirtualMemory::release(stack, stack_size);
        return false;
    }
    const int status = aether_interrupt_configure(
        reinterpret_cast<uintptr_t>(handle_interrupt), &_interrupt_gate);
    if (status != AETHER_OK ||
        aether_fault_configure(reinterpret_cast<uintptr_t>(handle_fault),
                               reinterpret_cast<uintptr_t>(stack),
                               stack_size) != AETHER_OK) {
        if (status == AETHER_OK)
            aether_interrupt_configure(0, nullptr);
        AetherVirtualMemory::release(stack, stack_size);
        return false;
    }
    _fault_stack = stack;
    _fault_stack_size = stack_size;
    return true;
}

void OSThread::remove_fault_handler() {
    if (_fault_stack != nullptr) {
        guarantee(aether_fault_configure(0, 0, 0) == AETHER_OK &&
                      aether_interrupt_configure(0, nullptr) == AETHER_OK,
                  "could not unregister fault handler");
        guarantee(AetherVirtualMemory::release(_fault_stack,
                                               _fault_stack_size) == AETHER_OK,
                  "could not release fault stack");
        _fault_stack = nullptr;
        _fault_stack_size = 0;
    }
}
