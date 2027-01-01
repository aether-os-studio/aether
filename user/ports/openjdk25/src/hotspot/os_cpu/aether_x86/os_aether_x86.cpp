// SPDX-License-Identifier: GPL-2.0-only

#include "asm/macroAssembler.hpp"
#include "interpreter/interpreter.hpp"
#include "runtime/frame.inline.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/os.hpp"
#include "runtime/safefetch.hpp"
#include "runtime/vm_version.hpp"

extern "C" {
#include <aether/thread.h>
}

address os::current_stack_pointer() {
    uintptr_t sp;
    asm volatile("mov %%rsp, %0" : "=r"(sp));
    return reinterpret_cast<address>(sp);
}

char *os::non_memory_address_word() {
    return reinterpret_cast<char *>(UINTPTR_MAX);
}

address os::fetch_frame_from_context(const void *context, intptr_t **sp,
                                     intptr_t **fp) {
    const auto *registers = static_cast<const aether_registers *>(context);
    if (sp != nullptr) {
        *sp = registers == nullptr
                  ? nullptr
                  : reinterpret_cast<intptr_t *>(registers->stack);
    }
    if (fp != nullptr) {
        *fp = registers == nullptr ? nullptr
                                   : reinterpret_cast<intptr_t *>(
                                         registers->general[AETHER_X86_RBP]);
    }
    return registers == nullptr ? nullptr
                                : reinterpret_cast<address>(registers->pc);
}

frame os::fetch_frame_from_context(const void *context) {
    intptr_t *sp;
    intptr_t *fp;
    address pc = fetch_frame_from_context(context, &sp, &fp);
    return sp == nullptr ? frame() : frame(sp, fp, pc);
}

frame os::fetch_compiled_frame_from_context(const void *context) {
    intptr_t *sp;
    intptr_t *fp;
    fetch_frame_from_context(context, &sp, &fp);
    // The stack bang performed by compiled code precedes construction of the
    // callee's frame but follows the call instruction that pushed the return
    // PC.
    return sp == nullptr ? frame()
                         : frame(sp + 1, fp, reinterpret_cast<address>(*sp));
}

intptr_t *os::fetch_bcp_from_context(const void *context) {
    const auto *registers = static_cast<const aether_registers *>(context);
    assert(registers != nullptr &&
               Interpreter::contains(reinterpret_cast<address>(registers->pc)),
           "an interpreter frame is required");
    return reinterpret_cast<intptr_t *>(registers->general[AETHER_X86_R13]);
}

frame os::get_sender_for_C_frame(frame *current) {
    return frame(current->sender_sp(), current->link(), current->sender_pc());
}

frame os::current_frame() {
    auto *fp = static_cast<intptr_t *>(__builtin_frame_address(0));
    frame current(reinterpret_cast<intptr_t *>(current_stack_pointer()), fp,
                  CAST_FROM_FN_PTR(address, os::current_frame));
    return is_first_C_frame(&current) ? frame()
                                      : get_sender_for_C_frame(&current);
}

void os::breakpoint() { asm volatile("int3"); }

extern "C" void breakpoint() { os::breakpoint(); }

void os::setup_fpu() {
    // The x86-64 ABI starts threads with the standard FP control words.
}

int os::extra_bang_size_in_bytes() { return VM_Version::L1_line_size(); }

juint os::cpu_microcode_revision() { return 0; }

int os::get_native_stack(address *stack, int size, int skip) {
    address top;
    size_t stack_size;
    current_stack_base_and_size(&top, &stack_size);
    if (top == nullptr || stack_size < 2 * sizeof(uintptr_t))
        return 0;
    const uintptr_t high = reinterpret_cast<uintptr_t>(top);
    const uintptr_t low = high - stack_size;
    uintptr_t fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    int found = 0;
    while (found < size && fp >= low && fp <= high - 2 * sizeof(uintptr_t) &&
           is_aligned(fp, sizeof(uintptr_t))) {
        auto *frame = reinterpret_cast<intptr_t *>(fp);
        const uintptr_t next = SafeFetchN(frame, 0);
        const uintptr_t pc = SafeFetchN(frame + 1, 0);
        if (pc == 0)
            break;
        if (skip > 0)
            --skip;
        else
            stack[found++] = reinterpret_cast<address>(pc);
        if (next <= fp)
            break;
        fp = next;
    }
    return found;
}

void MacroAssembler::int3() {
    call(RuntimeAddress(CAST_FROM_FN_PTR(address, os::breakpoint)));
}

frame JavaThread::pd_last_frame() {
    assert(has_last_Java_frame() && _anchor.walkable(),
           "last frame is not walkable");
    return frame(_anchor.last_Java_sp(), _anchor.last_Java_fp(),
                 _anchor.last_Java_pc());
}

bool JavaThread::pd_get_top_frame_for_signal_handler(frame *result,
                                                     void *context,
                                                     bool in_java) {
    return pd_get_top_frame(result, context, in_java);
}

bool JavaThread::pd_get_top_frame_for_profiling(frame *result, void *context,
                                                bool in_java) {
    return pd_get_top_frame(result, context, in_java);
}

bool JavaThread::pd_get_top_frame(frame *result, void *context, bool in_java) {
    if (has_last_Java_frame() && frame_anchor()->walkable()) {
        *result = pd_last_frame();
        return true;
    }
    if (!in_java)
        return false;
    intptr_t *sp;
    intptr_t *fp;
    address pc = os::fetch_frame_from_context(context, &sp, &fp);
    if (pc == nullptr || sp == nullptr)
        return false;
    frame candidate(sp, fp, pc);
    if (!candidate.safe_for_sender(this)) {
#if COMPILER2_OR_JVMCI
        // Compiled code can use RBP as a general-purpose register.
        candidate = frame(sp, nullptr, pc);
        if (!candidate.safe_for_sender(this))
            return false;
#else
        return false;
#endif
    }
    *result = candidate;
    return true;
}

void JavaThread::cache_global_variables() {}
