#include "aetherParkPermit.hpp"
#include "aetherVirtualMemory.hpp"

extern "C" {
#include <aether/boot.h>
#include <aether/interrupt.h>
#include <aether/syscall.h>
}

namespace vm = AetherVirtualMemory;

static aether_interrupt_gate gate{};
static uintptr_t fault_address;
static uintptr_t fault_stack_begin;
static uintptr_t fault_stack_end;
static volatile unsigned faults;

extern "C" int read_guarded(const char *address);
extern "C" const char resume_read_guarded[];

asm(".pushsection .text\n"
    ".type read_guarded,@function\n"
    "read_guarded:\n"
    "movzbl (%rdi),%eax\n"
    "ret\n"
    "resume_read_guarded:\n"
    "mov $-1,%eax\n"
    "ret\n"
    ".size read_guarded,.-read_guarded\n"
    ".popsection\n");

static void unexpected_interrupt(aether_registers *) {
    aether_program_exit(AETHER_INTERRUPTED);
}

static void fault_handler(aether_registers *registers, uint64_t syndrome,
                          uintptr_t address, int64_t status) {
    const uintptr_t frame = reinterpret_cast<uintptr_t>(registers);
    if (address != fault_address || syndrome >> 32 != 14 || status >= 0 ||
        frame < fault_stack_begin || frame >= fault_stack_end) {
        aether_program_exit(AETHER_FAULT);
    }
    ++faults;
    registers->pc = reinterpret_cast<uintptr_t>(resume_read_guarded);
    __atomic_store_n(&gate.disabled, 0, __ATOMIC_RELEASE);
    aether_context_restore(registers);
    aether_program_exit(AETHER_FAULT);
}

static bool read_faults(const char *address) {
    fault_address = reinterpret_cast<uintptr_t>(address);
    const unsigned before = faults;
    return read_guarded(address) == -1 && faults == before + 1;
}

static bool run_code(char *address, unsigned char immediate) {
    // mov $immediate, %eax; ret
    const unsigned char code[] = {0xb8, immediate, 0, 0, 0, 0xc3};
    for (size_t i = 0; i < sizeof(code); ++i) {
        address[i] = static_cast<char>(code[i]);
    }
    if (aether_sync_code() != AETHER_OK) {
        return false;
    }
    return reinterpret_cast<int (*)()>(address)() == immediate;
}

static bool check_memory(char *memory, size_t page) {
    // The middle page is a guard. The adjacent mappings must survive an
    // uncommit, and the unmapped address must be available for a new mapping.
    char *guard = memory + page;
    char *data = guard + page;
    if (!read_faults(memory) || !read_faults(guard) ||
        vm::reserve(page, guard) != nullptr ||
        vm::commit(memory, page, true) != AETHER_OK ||
        vm::commit(data, page, false) != AETHER_OK || !run_code(memory, 17)) {
        return false;
    }
    data[0] = 42;
    if (vm::protect(data, page, vm::Access::none) != AETHER_OK ||
        !read_faults(data) ||
        vm::protect(data, page, vm::Access::read_write) != AETHER_OK ||
        data[0] != 42 || vm::uncommit(memory, page) != AETHER_OK ||
        !read_faults(memory) || !read_faults(guard) || data[0] != 42 ||
        vm::reserve(page, memory) != nullptr ||
        vm::commit(memory, page, true) != AETHER_OK || memory[0] != 0 ||
        !run_code(memory, 29)) {
        return false;
    }
    return vm::discard(data, page) == AETHER_OK && data[0] == 0;
}

struct rendezvous {
    AetherParkPermit start;
    AetherParkPermit ready;
};

static void worker(uint64_t argument) {
    auto *sync =
        reinterpret_cast<rendezvous *>(static_cast<uintptr_t>(argument));
    if (sync->start.wait(aether_deadline_after_ms(5000)) != AETHER_OK)
        aether_thread_exit(AETHER_TIMED_OUT);
    if (sync->start.wait(0) != AETHER_TIMED_OUT)
        aether_thread_exit(AETHER_FAULT);
    sync->ready.signal();
    uint32_t idle = 0;
    if (aether_futex_wait(&idle, 0, aether_deadline_after_ms(10)) !=
        AETHER_TIMED_OUT)
        aether_thread_exit(AETHER_FAULT);
    aether_thread_exit(AETHER_OK);
}

static bool check_threads(size_t stack_size) {
    rendezvous sync;
    char *stack = vm::reserve(stack_size);
    if (stack == nullptr || vm::commit(stack, stack_size, false) != AETHER_OK)
        return false;
    aether_thread_options options{};
    options.entry = reinterpret_cast<uintptr_t>(worker);
    options.stack = aether_thread_entry_stack(
        reinterpret_cast<uintptr_t>(stack) + stack_size);
    options.argument = reinterpret_cast<uintptr_t>(&sync);
    options.cpu = AETHER_CPU_ANY;
    const int64_t created = aether_thread_create(&options);
    if (created < 0)
        return false;
    const auto thread = static_cast<aether_handle_t>(created);
    struct aether_thread_info info;
    sync.start.signal();
    sync.start.signal();
    if (aether_wait_thread(thread, 0) != AETHER_OK ||
        aether_thread_info(thread, &info) != AETHER_OK ||
        info.state != AETHER_THREAD_BLOCKED ||
        aether_unblock_thread(thread) != AETHER_OK ||
        sync.ready.wait(aether_deadline_after_ms(5000)) != AETHER_OK ||
        aether_wait_thread(thread, UINT64_MAX) != AETHER_OK ||
        aether_thread_info(thread, &info) != AETHER_OK ||
        info.state != AETHER_THREAD_DEAD ||
        info.exit_reason != AETHER_EXIT_NORMAL || info.exit_code != AETHER_OK ||
        aether_destroy_handle(thread) != AETHER_OK)
        aether_program_exit(AETHER_FAULT);
    return vm::release(stack, stack_size) == AETHER_OK;
}

extern "C" int aether_main(const aether_bootstrap *) {
    aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info)) {
        return AETHER_FAULT;
    }
    const size_t page = info.page_size;
    const size_t stack_size = 4 * page;
    char *stack = vm::reserve(stack_size);
    char *memory = vm::reserve(3 * page);
    if (stack == nullptr || memory == nullptr) {
        return AETHER_NO_MEMORY;
    }
    fault_stack_begin = reinterpret_cast<uintptr_t>(stack);
    fault_stack_end = fault_stack_begin + stack_size;
    if (vm::commit(stack, stack_size, false) != AETHER_OK ||
        aether_interrupt_configure(
            reinterpret_cast<uintptr_t>(unexpected_interrupt), &gate) !=
            AETHER_OK ||
        aether_fault_configure(reinterpret_cast<uintptr_t>(fault_handler),
                               fault_stack_begin, stack_size) != AETHER_OK ||
        !check_memory(memory, page) ||
        vm::release(memory, 3 * page) != AETHER_OK ||
        vm::reserve(3 * page, memory) != memory || !read_faults(memory) ||
        vm::release(memory, 3 * page) != AETHER_OK ||
        aether_fault_configure(0, 0, 0) != AETHER_OK ||
        aether_interrupt_configure(0, nullptr) != AETHER_OK ||
        vm::release(stack, stack_size) != AETHER_OK ||
        !check_threads(stack_size)) {
        return AETHER_FAULT;
    }
    const char success[] =
        "jit-memory: executable pages, guard faults and thread waits passed";
    return aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
}
