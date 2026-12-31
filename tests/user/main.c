#include <aether/syscall.h>
#include <aether/ipc.h>
#include <aether/interrupt.h>
#include "protocol.h"

static struct user_test_results *const results = (void *)TEST_SHARED;
extern int test_vectors(unsigned int iterations);
extern int test_interrupt_vectors(atomic_uint *count, atomic_uint *ready);
extern void test_interrupt_clobber(void);
extern uint64_t test_tls(void);
extern void test_fault_readonly(void);
extern void test_fault_kernel(void);
extern const uint8_t test_payload_start[], test_payload_end[];

static void check_at(int condition, unsigned int line) {
    if (!condition) {
        atomic_fetch_add_explicit(&results->errors, 1, memory_order_relaxed);
        unsigned int expected = 0;
        (void)atomic_compare_exchange_strong_explicit(
            &results->first_failure, &expected, line, memory_order_relaxed,
            memory_order_relaxed);
    }
}

#define check(condition) check_at((condition), __LINE__)

static void worker(uint64_t index) {
    while (atomic_load_explicit(&results->stop, memory_order_acquire) == 0)
        atomic_fetch_add_explicit(&results->counters[index], 1,
                                  memory_order_relaxed);
    check(test_vectors(1000) == 0);
    aether_thread_exit((int64_t)index);
}

static void redirected(void) {
    check(test_tls() == 0xabcdef);
    atomic_fetch_add_explicit(&results->redirected, 1, memory_order_release);
    aether_thread_exit(73);
}

static int64_t create(uint64_t entry, uint64_t argument, uint32_t cpu,
                      unsigned int stack) {
    struct aether_thread_options options = {
        .entry = entry,
        .stack = aether_thread_entry_stack(TEST_STACK + (stack + 1) * 0x10000),
        .argument = argument,
        .cpu = cpu};
    return aether_thread_create(&options);
}

static struct aether_thread_info wait_dead(aether_handle_t handle) {
    struct aether_thread_info info = {0};
    int64_t begin = aether_clock(AETHER_CLOCK_MONOTONIC);
    for (;;) {
        check(aether_thread_info(handle, &info) == AETHER_OK);
        if (info.state == AETHER_THREAD_DEAD)
            return info;
        if (aether_clock(AETHER_CLOCK_MONOTONIC) - begin >
            INT64_C(3000000000)) {
            check(0);
            return info;
        }
        (void)aether_yield();
    }
}

static void futex_worker(uint64_t address) {
    int result = aether_futex_wait((const uint32_t *)address, 0, UINT64_MAX);
    aether_thread_exit(result);
}

static void wait_blocked(aether_handle_t handle) {
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(3000000000);
    struct aether_thread_info info;
    do {
        check(aether_thread_info(handle, &info) == AETHER_OK);
        if (info.state == AETHER_THREAD_BLOCKED)
            return;
        (void)aether_yield();
    } while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    check(0);
}

struct mixed_wait {
    struct aether_queue_wait queue;
    struct aether_futex_wait word;
};

static void mixed_worker(uint64_t address) {
    const struct mixed_wait *wait = (const void *)(uintptr_t)address;
    int result = aether_wait_sources(
        &wait->queue, 1, &wait->word, 1,
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(3000000000));
    aether_thread_exit(result);
}

static void mixed_tests(uint32_t *word) {
    int64_t queue = aether_queue_create(4);
    check(queue > 0);
    int64_t channel = aether_channel_create((uint64_t)queue);
    check(channel > 0);
    struct mixed_wait wait = {
        .queue = {(uint64_t)queue, AETHER_QUEUE_WAIT_NEXT},
        .word = {.address = (uintptr_t)word}};
    check(aether_wait_sources(&wait.queue, 1, &wait.word, 1, 0) ==
          AETHER_TIMED_OUT);
    wait.word.expected = 1;
    check(aether_wait_sources(&wait.queue, 1, &wait.word, 1, UINT64_MAX) ==
          AETHER_BUSY);
    wait.word.expected = 0;
    for (int source = 0; source < 2; ++source) {
        int64_t handle = create((uintptr_t)mixed_worker, (uintptr_t)&wait,
                                AETHER_CPU_ANY, 0);
        check(handle > 0 &&
              aether_unblock_thread((uint64_t)handle) == AETHER_OK);
        wait_blocked((uint64_t)handle);
        if (source)
            check(aether_channel_send((uint64_t)channel,
                                      &(struct aether_message){.cookie = 1}) ==
                  AETHER_OK);
        else
            check(aether_futex_wake(word, 1) == 1);
        check(wait_dead((uint64_t)handle).exit_code == AETHER_OK);
        check(aether_destroy_handle((uint64_t)handle) == AETHER_OK);
        check(aether_futex_wake(word, UINT32_MAX) == 0);
    }
    check(aether_wait_sources(&wait.queue, 1, &wait.word, 1, UINT64_MAX) ==
          AETHER_OK);
    check(aether_destroy_handle((uint64_t)channel) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)queue) == AETHER_OK);
}

static void futex_tests(void) {
    uint32_t *word = (void *)0x700000;
    int64_t memory =
        aether_memory_create(4096, AETHER_PROT_READ | AETHER_PROT_WRITE);
    check(memory > 0);
    check(aether_map_fixed(0, (uintptr_t)word, (uint64_t)memory, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    check(aether_map_fixed(0, 0x710000, (uint64_t)memory, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    mixed_tests(word);
    check(aether_futex_wait(word, 1, UINT64_MAX) == AETHER_BUSY);
    check(aether_futex_wait((void *)0x700001, 0, 0) == AETHER_INVALID);
    check(aether_futex_wait(word, 0, 0) == AETHER_TIMED_OUT);
    check(aether_futex_wait(word, 0,
                            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                UINT64_C(1000000)) == AETHER_TIMED_OUT);
    aether_handle_t handles[2];
    for (unsigned int index = 0; index < 2; ++index) {
        int64_t handle =
            create((uintptr_t)futex_worker, 0x710000, AETHER_CPU_ANY, index);
        check(handle > 0);
        handles[index] = (uint64_t)handle;
        check(aether_unblock_thread(handles[index]) == AETHER_OK);
        wait_blocked(handles[index]);
    }
    check(aether_futex_wake(word + 1, UINT32_MAX) == 0);
    check(aether_futex_wake(word, 0) == 0);
    check(aether_futex_wake(word, 1) == 1);
    check(aether_unmap(0, 0x710000, 4096) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)memory) == AETHER_OK);
    check(aether_futex_wake(word, UINT32_MAX) == 1);
    for (unsigned int index = 0; index < 2; ++index) {
        struct aether_thread_info info = wait_dead(handles[index]);
        check(info.exit_code == AETHER_OK);
        check(aether_destroy_handle(handles[index]) == AETHER_OK);
    }
    int64_t handle =
        create((uintptr_t)futex_worker, (uintptr_t)word, AETHER_CPU_ANY, 0);
    check(handle > 0 && aether_unblock_thread((uint64_t)handle) == AETHER_OK);
    wait_blocked((uint64_t)handle);
    check(aether_unblock_thread((uint64_t)handle) == AETHER_OK);
    struct aether_thread_info info = wait_dead((uint64_t)handle);
    check(info.exit_code == AETHER_INTERRUPTED);
    check(aether_destroy_handle((uint64_t)handle) == AETHER_OK);
    handle =
        create((uintptr_t)futex_worker, (uintptr_t)word, AETHER_CPU_ANY, 0);
    check(handle > 0 && aether_unblock_thread((uint64_t)handle) == AETHER_OK);
    wait_blocked((uint64_t)handle);
    check(aether_destroy_handle((uint64_t)handle) == AETHER_OK);
    check(aether_futex_wake(word, UINT32_MAX) == 0);
    check(aether_unmap(0, (uintptr_t)word, 4096) == AETHER_OK);
    check(aether_futex_wake(word, 1) == AETHER_NOT_FOUND);
}

static struct aether_interrupt_gate interrupt_gate;
static atomic_uint interrupt_count;
static atomic_uint interrupt_ready;

static _Noreturn void interrupted(struct aether_registers *registers) {
    check(__atomic_load_n(&interrupt_gate.disabled, __ATOMIC_RELAXED) == 1);
    atomic_fetch_add_explicit(&interrupt_count, 1, memory_order_release);
    struct aether_registers invalid = *registers;
    invalid.pc = UINT64_MAX;
    check(aether_context_restore(&invalid) == AETHER_INVALID);
    test_interrupt_clobber();
    __atomic_store_n(&interrupt_gate.disabled, 0, __ATOMIC_RELEASE);
    (void)aether_context_restore(registers);
    check(0);
    aether_thread_exit(1);
}

static void interrupt_worker(uint64_t queue) {
    check(aether_interrupt_configure((uintptr_t)interrupted, &interrupt_gate) ==
          AETHER_OK);
    if (queue == 0) {
        check(test_interrupt_vectors(&interrupt_count, &interrupt_ready) == 0);
    } else {
        check(aether_queue_wait(queue, (void *)0x720000, UINT64_MAX) ==
              AETHER_INTERRUPTED);
    }
    aether_thread_exit(0);
}

static void interrupt_tests(void) {
    check(aether_thread_interrupt(0) == AETHER_NOT_SUPPORTED);
    check(aether_interrupt_configure(UINT64_MAX, &interrupt_gate) ==
          AETHER_INVALID);
    check(aether_interrupt_configure((uintptr_t)interrupted, (void *)1) ==
          AETHER_INVALID);
    check(aether_context_restore((void *)UINT64_MAX) != AETHER_OK);
    interrupt_gate.disabled = 1;
    check(aether_interrupt_configure((uintptr_t)interrupted, &interrupt_gate) ==
          AETHER_OK);
    check(aether_thread_interrupt(0) == AETHER_OK);
    check(aether_thread_interrupt(0) == AETHER_OK);
    check(atomic_load_explicit(&interrupt_count, memory_order_acquire) == 0);
    check(__atomic_load_n(&interrupt_gate.pending, __ATOMIC_ACQUIRE) == 1);
    uint32_t word = 0;
    check(aether_futex_wait(&word, 0, UINT64_MAX) == AETHER_INTERRUPTED);
    check(aether_futex_wait(&word, 0,
                            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                UINT64_C(1000000)) == AETHER_TIMED_OUT);
    __atomic_store_n(&interrupt_gate.disabled, 0, __ATOMIC_RELEASE);
    check(aether_yield() == AETHER_OK);
    check(atomic_load_explicit(&interrupt_count, memory_order_acquire) == 1);
    check(aether_interrupt_configure(0, NULL) == AETHER_OK);
    check(aether_thread_interrupt(0) == AETHER_NOT_SUPPORTED);
    for (unsigned int pass = 0; pass < 2; ++pass) {
        int64_t queue = pass != 0 ? aether_queue_create(2) : 0;
        check(queue >= 0);
        if (queue != 0)
            check(aether_queue_map_fixed((uint64_t)queue, 0, 0x720000) ==
                  AETHER_OK);
        atomic_store_explicit(&interrupt_count, 0, memory_order_relaxed);
        atomic_store_explicit(&interrupt_ready, 0, memory_order_relaxed);
        int64_t target = create((uintptr_t)interrupt_worker, (uint64_t)queue,
                                results->cpus > 1 ? 1 : 0, 0);
        check(target > 0);
        int64_t restricted =
            aether_duplicate_handle((uint64_t)target, 0, AETHER_RIGHT_INSPECT);
        check(restricted > 0);
        check(aether_thread_interrupt((uint64_t)restricted) == AETHER_DENIED);
        check(aether_destroy_handle((uint64_t)restricted) == AETHER_OK);
        check(aether_unblock_thread((uint64_t)target) == AETHER_OK);
        if (queue == 0) {
            uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                UINT64_C(3000000000);
            while (atomic_load_explicit(&interrupt_ready,
                                        memory_order_acquire) == 0 &&
                   (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
                (void)aether_yield();
            check(atomic_load_explicit(&interrupt_ready,
                                       memory_order_acquire) != 0);
        } else {
            wait_blocked((uint64_t)target);
        }
        check(aether_thread_interrupt((uint64_t)target) == AETHER_OK);
        struct aether_thread_info info = wait_dead((uint64_t)target);
        check(info.exit_reason == AETHER_EXIT_NORMAL && info.exit_code == 0);
        check(atomic_load_explicit(&interrupt_count, memory_order_acquire) ==
              1);
        check(aether_thread_interrupt((uint64_t)target) == AETHER_CLOSED);
        check(aether_destroy_handle((uint64_t)target) == AETHER_OK);
        if (queue != 0) {
            const struct aether_queue_header *header = (void *)0x720000;
            check(aether_unmap(0, 0x720000, header->mapping_size) == AETHER_OK);
            check(aether_destroy_handle((uint64_t)queue) == AETHER_OK);
        }
    }
}

static void fault_test(uint64_t entry, unsigned int stack) {
    int64_t handle = create(entry, 0, AETHER_CPU_ANY, stack);
    check(handle > 0);
    check(aether_unblock_thread((uint64_t)handle) == AETHER_OK);
    struct aether_thread_info info = wait_dead((uint64_t)handle);
    check(info.exit_reason == AETHER_EXIT_FAULT);
    check(aether_destroy_handle((uint64_t)handle) == AETHER_OK);
}

static void self_close(uint64_t handle) {
    (void)aether_destroy_handle(handle);
    atomic_fetch_add_explicit(&results->forbidden, 1, memory_order_relaxed);
    aether_thread_exit(1);
}

static void panic_worker(void) { aether_log_panic((void *)UINT64_MAX, 1); }

static void pause_worker(void) {
    for (;;)
        atomic_fetch_add_explicit(&results->counters[0], 1,
                                  memory_order_relaxed);
}

static void ipc_receiver(uint64_t queue) {
    const struct aether_queue_header *mapping = (void *)0x600000;
    for (unsigned int index = 0; index < 128;) {
        struct aether_completion completion;
        aether_handle_t memory;
        int error = aether_queue_receive(queue, mapping, &completion, &memory);
        if (error == AETHER_BUSY) {
            (void)aether_yield();
            continue;
        }
        check(error == AETHER_OK && memory != 0 && completion.cookie == index);
        check(completion.control_length == 1 && completion.control[0] == 42);
        check(aether_map_fixed(0, 0x300000, memory, 0, 4096,
                               AETHER_PROT_READ | AETHER_PROT_WRITE) ==
              AETHER_OK);
        _Atomic uint64_t *data = (void *)0x300000;
        check(atomic_load_explicit(data, memory_order_relaxed) == 0x12345678);
        check(completion.sender_thread != 0 && completion.sender_program != 0 &&
              completion.sender_thread ==
                  atomic_load_explicit(data + 2, memory_order_relaxed) &&
              completion.sender_program ==
                  atomic_load_explicit(data + 3, memory_order_relaxed));
        atomic_store_explicit(data + 1, index + 1, memory_order_release);
        check(aether_memory_seal(memory) == AETHER_DENIED);
        check(aether_unmap(0, 0x300000, 4096) == AETHER_OK);
        check(aether_destroy_handle(memory) == AETHER_OK);
        ++index;
    }
    atomic_store_explicit(&results->ipc_done, 1, memory_order_release);
    aether_thread_exit(0);
}

static void lifecycle_tests(void) {
    int64_t handle = create((uintptr_t)self_close, 0, 0, 0);
    check(handle > 0);
    struct aether_registers registers;
    check(aether_get_registers((uint64_t)handle, &registers) == AETHER_OK);
    check(aether_thread_redirect((uint64_t)handle, registers.pc,
                                 registers.stack,
                                 (uint64_t)handle) == AETHER_OK);
    check(aether_unblock_thread((uint64_t)handle) == AETHER_OK);
    int64_t close_deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(3000000000);
    int result;
    do {
        result = aether_thread_info((uint64_t)handle, (void *)&registers);
        if (result == AETHER_BAD_HANDLE)
            break;
        check(result == AETHER_OK);
        (void)aether_yield();
    } while (aether_clock(AETHER_CLOCK_MONOTONIC) < close_deadline);
    check(result == AETHER_BAD_HANDLE);
    check(atomic_load_explicit(&results->forbidden, memory_order_relaxed) == 0);
    int64_t isolated_handles = aether_handle_space_create();
    check(isolated_handles > 0);
    struct aether_thread_options options = {
        .handle_space = (uint64_t)isolated_handles,
        .entry = (uintptr_t)panic_worker,
        .stack = aether_thread_entry_stack(TEST_STACK + 0x10000),
        .cpu = AETHER_CPU_ANY};
    int64_t siblings[2];
    siblings[0] = aether_thread_create(&options);
    options.stack += 0x10000;
    siblings[1] = aether_thread_create(&options);
    check(siblings[0] > 0 && siblings[1] > 0);
    check(aether_unblock_thread((uint64_t)siblings[0]) == AETHER_OK);
    for (unsigned int index = 0; index < 2; ++index) {
        struct aether_thread_info info = wait_dead((uint64_t)siblings[index]);
        check(info.exit_reason == AETHER_EXIT_PANIC);
        check(aether_destroy_handle((uint64_t)siblings[index]) == AETHER_OK);
    }
    options.entry = (uintptr_t)pause_worker;
    options.stack = aether_thread_entry_stack(TEST_STACK + 0x10000);
    siblings[0] = aether_thread_create(&options);
    options.stack += 0x10000;
    siblings[1] = aether_thread_create(&options);
    check(siblings[0] > 0 && siblings[1] > 0);
    struct aether_thread_info member, own;
    struct aether_program_info group;
    check(aether_program_info((uint64_t)siblings[0], &group) == AETHER_OK &&
          group.state == AETHER_PROGRAM_RUNNING && group.members == 2);
    uint64_t group_identifier = group.identifier;
    check(aether_call6(AETHER_SYS_PAUSE_PROGRAM, (uint64_t)siblings[0], 1, 0, 0,
                       0, 0) == AETHER_INVALID);
    check(aether_unblock_thread((uint64_t)siblings[0]) == AETHER_OK);
    check(aether_unblock_thread((uint64_t)siblings[1]) == AETHER_OK);
    (void)aether_yield();
    check(aether_pause_program((uint64_t)siblings[0]) == AETHER_OK);
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(3000000000);
    do {
        check(aether_program_info((uint64_t)siblings[0], &group) == AETHER_OK);
        if (group.state == AETHER_PROGRAM_PAUSED)
            break;
        (void)aether_yield();
    } while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    check(group.state == AETHER_PROGRAM_PAUSED && group.members == 2);
    uint64_t paused_counter =
        atomic_load_explicit(&results->counters[0], memory_order_relaxed);
    for (unsigned int index = 0; index < 64; ++index)
        (void)aether_yield();
    check(atomic_load_explicit(&results->counters[0], memory_order_relaxed) ==
          paused_counter);
    check(aether_block_thread((uint64_t)siblings[1]) == AETHER_OK);
    check(aether_resume_program((uint64_t)siblings[0]) == AETHER_OK);
    check(aether_thread_info((uint64_t)siblings[1], &member) == AETHER_OK &&
          member.state == AETHER_THREAD_BLOCKED);
    deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(3000000000);
    while (atomic_load_explicit(&results->counters[0], memory_order_relaxed) ==
               paused_counter &&
           aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_yield();
    check(atomic_load_explicit(&results->counters[0], memory_order_relaxed) !=
          paused_counter);
    check(aether_block_thread((uint64_t)siblings[0]) == AETHER_OK);
    check(aether_thread_info((uint64_t)siblings[1], &member) == AETHER_OK);
    check(aether_thread_info(0, &own) == AETHER_OK);
    int64_t restricted = aether_duplicate_handle(
        (uint64_t)siblings[0], 0, AETHER_RIGHT_ALL & ~AETHER_RIGHT_GROUP);
    check(restricted > 0);
    check(aether_stop_program((uint64_t)restricted, 91) == AETHER_DENIED);
    check(aether_pause_program((uint64_t)restricted) == AETHER_DENIED);
    check(aether_resume_program((uint64_t)restricted) == AETHER_DENIED);
    check(aether_program_info((uint64_t)restricted, &group) == AETHER_DENIED);
    check(aether_program_thread((uint64_t)restricted, member.identifier) ==
          AETHER_DENIED);
    check(aether_destroy_handle((uint64_t)restricted) == AETHER_OK);
    restricted = aether_duplicate_handle(
        (uint64_t)siblings[0], 0, AETHER_RIGHT_GROUP | AETHER_RIGHT_INSPECT);
    check(restricted > 0);
    check(aether_program_info((uint64_t)restricted, &group) == AETHER_OK);
    check(aether_stop_program((uint64_t)restricted, 91) == AETHER_DENIED);
    check(aether_program_info((uint64_t)restricted, NULL) == AETHER_INVALID);
    check(aether_call6(AETHER_SYS_PROGRAM_INFO, (uint64_t)restricted,
                       (uintptr_t)&group, 1, 0, 0, 0) == AETHER_INVALID);
    check(aether_destroy_handle((uint64_t)restricted) == AETHER_OK);
    check(aether_program_thread((uint64_t)siblings[0], own.identifier) ==
          AETHER_NOT_FOUND);
    check(aether_stop_thread((uint64_t)siblings[0], 7) == AETHER_OK);
    check(aether_program_info((uint64_t)siblings[0], &group) == AETHER_OK &&
          group.state == AETHER_PROGRAM_RUNNING && group.members == 1 &&
          group.identifier == group_identifier);
    int64_t selected =
        aether_program_thread((uint64_t)siblings[0], member.identifier);
    check(selected > 0);
    check(aether_stop_program((uint64_t)selected, 91) == AETHER_DENIED);
    check(aether_pause_program((uint64_t)siblings[0]) == AETHER_OK);
    check(aether_unblock_thread((uint64_t)siblings[1]) == AETHER_OK);
    check(aether_program_info((uint64_t)siblings[0], &group) == AETHER_OK &&
          group.state == AETHER_PROGRAM_PAUSED);
    check(aether_stop_program((uint64_t)siblings[0], 91) == AETHER_OK);
    member = wait_dead((uint64_t)selected);
    check(member.exit_reason == AETHER_EXIT_TERMINATED &&
          member.exit_code == 91);
    check(aether_program_info((uint64_t)siblings[0], &group) == AETHER_OK &&
          group.state == AETHER_PROGRAM_DEAD && group.members == 0 &&
          group.exit_reason == AETHER_EXIT_TERMINATED && group.exit_code == 91);
    int64_t replacement = aether_thread_create(&options);
    check(replacement > 0);
    check(aether_stop_program((uint64_t)siblings[0], 92) == AETHER_CLOSED);
    check(aether_pause_program((uint64_t)siblings[0]) == AETHER_CLOSED);
    check(aether_resume_program((uint64_t)siblings[0]) == AETHER_CLOSED);
    check(aether_program_thread((uint64_t)siblings[0], member.identifier) ==
          AETHER_CLOSED);
    check(aether_thread_info((uint64_t)replacement, &member) == AETHER_OK &&
          member.state == AETHER_THREAD_BLOCKED);
    check(aether_stop_program((uint64_t)replacement, 92) == AETHER_OK);
    check(aether_program_info((uint64_t)replacement, &group) == AETHER_OK &&
          group.identifier != group_identifier && group.exit_code == 92);
    check(aether_program_info((uint64_t)siblings[0], &group) == AETHER_OK &&
          group.identifier == group_identifier && group.exit_code == 91);
    check(aether_destroy_handle((uint64_t)replacement) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)selected) == AETHER_OK);
    for (unsigned int index = 0; index < 2; ++index)
        check(aether_destroy_handle((uint64_t)siblings[index]) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)isolated_handles) == AETHER_OK);
}

static void cloned_worker(uint64_t self) {
    struct aether_thread_info own, inherited;
    int valid = aether_thread_info(0, &own) == AETHER_OK &&
                aether_thread_info(self, &inherited) == AETHER_OK &&
                own.identifier == inherited.identifier &&
                test_tls() == 0xabcdef;
    atomic_store_explicit(&results->forbidden, 123, memory_order_relaxed);
    aether_thread_exit(valid ? 97 : -1);
}

static void clone_tests(aether_handle_t peer, aether_handle_t peer_handles) {
    int64_t self =
        aether_duplicate_handle(peer, peer_handles, AETHER_RIGHT_ALL);
    check(self > 0);
    struct aether_thread_clone_result clone = {0};
    int64_t restricted = aether_duplicate_handle(peer, 0, AETHER_RIGHT_INSPECT);
    check(restricted > 0);
    check(aether_thread_clone((uint64_t)restricted, &clone) == AETHER_DENIED);
    check(aether_stop_thread((uint64_t)restricted, 0) == AETHER_DENIED);
    check(aether_destroy_handle((uint64_t)restricted) == AETHER_OK);
    check(aether_thread_clone(peer, (void *)UINT64_MAX) < 0);
    check(aether_thread_clone(peer, (void *)TEST_TEXT) == AETHER_DENIED);
    struct aether_registers registers;
    check(aether_get_registers(peer, &registers) == AETHER_OK);
    registers.tls = 0xabcdef;
    check(aether_set_registers(peer, &registers) == AETHER_OK);
    check(aether_thread_clone(peer, &clone) == AETHER_OK);
    check(clone.thread != 0 && clone.address_space != 0 &&
          clone.handle_space != 0);
    check(aether_get_registers(clone.thread, &registers) == AETHER_OK);
    check(registers.tls == 0xabcdef);
    check(aether_thread_redirect(clone.thread, (uintptr_t)cloned_worker,
                                 registers.stack, (uint64_t)self) == AETHER_OK);
    check(aether_unblock_thread(clone.thread) == AETHER_OK);
    struct aether_thread_info info = wait_dead(clone.thread);
    check(info.exit_reason == AETHER_EXIT_NORMAL && info.exit_code == 97);
    check(atomic_load_explicit(&results->forbidden, memory_order_relaxed) == 0);
    check(aether_destroy_handle(clone.thread) == AETHER_OK);
    check(aether_destroy_handle(clone.address_space) == AETHER_OK);
    check(aether_destroy_handle(clone.handle_space) == AETHER_OK);
    check(aether_thread_clone(peer, &clone) == AETHER_OK);
    check(aether_stop_thread(clone.thread, 73) == AETHER_OK);
    info = wait_dead(clone.thread);
    check(info.exit_reason == AETHER_EXIT_TERMINATED && info.exit_code == 73);
    check(aether_destroy_handle(clone.thread) == AETHER_OK);
    check(aether_destroy_handle(clone.address_space) == AETHER_OK);
    check(aether_destroy_handle(clone.handle_space) == AETHER_OK);
}

static void ipc_tests(void) {
    int64_t queue = aether_queue_create(8);
    check(queue > 0 && aether_queue_create(3) == AETHER_INVALID);
    int64_t channel = aether_channel_create((uint64_t)queue);
    int64_t peer_space = aether_address_space_create();
    int64_t peer_handles = aether_handle_space_create();
    check(channel > 0 && peer_space > 0 && peer_handles > 0);
    check(aether_map_fixed((uint64_t)peer_space, TEST_TEXT,
                           results->text_handle, 0, results->text_size,
                           AETHER_PROT_READ | AETHER_PROT_EXECUTE) ==
          AETHER_OK);
    check(aether_map_fixed((uint64_t)peer_space, TEST_SHARED,
                           results->shared_handle, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    /* The peer runs the same image in its own space, so it needs a data page
     * of its own: its bss holds the word the 64-bit atomics lock. */
    int64_t peer_data = aether_memory_create(
        TEST_DATA_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    check(peer_data > 0);
    check(aether_map_fixed((uint64_t)peer_space, TEST_DATA, (uint64_t)peer_data,
                           0, TEST_DATA_SIZE,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)peer_data) == AETHER_OK);
    int64_t stack = aether_memory_create(TEST_STACK_SIZE,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
    check(stack > 0);
    check(aether_map_fixed((uint64_t)peer_space,
                           TEST_STACK + 0x10000 - TEST_STACK_SIZE,
                           (uint64_t)stack, 0, TEST_STACK_SIZE,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)stack) == AETHER_OK);
    check(aether_queue_map_fixed((uint64_t)queue, (uint64_t)peer_space,
                                 0x600000) == AETHER_OK);
    int64_t peer_queue = aether_duplicate_handle(
        (uint64_t)queue, (uint64_t)peer_handles, AETHER_RIGHT_READ);
    check(peer_queue > 0);
    struct aether_thread_options options = {
        .address_space = (uint64_t)peer_space,
        .handle_space = (uint64_t)peer_handles,
        .entry = (uintptr_t)ipc_receiver,
        .stack = aether_thread_entry_stack(TEST_STACK + 0x10000),
        .argument = (uint64_t)peer_queue,
        .cpu = AETHER_CPU_ANY};
    int64_t peer = aether_thread_create(&options);
    check(peer > 0);
    clone_tests((uint64_t)peer, (uint64_t)peer_handles);
    int64_t payload =
        aether_memory_create(4096, AETHER_PROT_READ | AETHER_PROT_WRITE);
    check(payload > 0);
    check(aether_map_fixed(0, 0x300000, (uint64_t)payload, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    _Atomic uint64_t *data = (void *)0x300000;
    atomic_store_explicit(data, 0x12345678, memory_order_relaxed);
    struct aether_thread_info sender;
    struct aether_program_info program;
    check(aether_thread_info(0, &sender) == AETHER_OK);
    check(aether_program_info(0, &program) == AETHER_OK);
    atomic_store_explicit(data + 2, sender.identifier, memory_order_relaxed);
    atomic_store_explicit(data + 3, program.identifier, memory_order_relaxed);
    check(aether_unblock_thread((uint64_t)peer) == AETHER_OK);
    struct aether_message message = {
        .memory = (uint64_t)payload,
        .length = 32,
        .rights = AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP,
        .control_length = 1,
        .control = {42}};
    for (unsigned int index = 0; index < 128;) {
        message.cookie = index;
        int error = aether_channel_send((uint64_t)channel, &message);
        if (error == AETHER_BUSY) {
            (void)aether_yield();
            continue;
        }
        check(error == AETHER_OK);
        ++index;
    }
    struct aether_thread_info info = wait_dead((uint64_t)peer);
    check(info.exit_reason == AETHER_EXIT_NORMAL);
    check(atomic_load_explicit(&results->ipc_done, memory_order_acquire) == 1);
    check(atomic_load_explicit(data + 1, memory_order_acquire) == 128);
    check(aether_unmap(0, 0x300000, 4096) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)payload) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)peer) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)peer_space) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)peer_handles) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)queue) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)channel) == AETHER_OK);
}

__attribute__((section(".text.entry"))) void test_main(void) {
    struct aether_kernel_info system_info;
    check(aether_get_kernel_info(AETHER_INFO_BASIC, 0, &system_info,
                                 sizeof(system_info)) ==
          (int64_t)sizeof(system_info));
    check(system_info.abi_version == AETHER_INFO_ABI_VERSION &&
          system_info.cpu_count == results->cpus);
    if (system_info.firmware_source == AETHER_FIRMWARE_DTB) {
        check(aether_get_kernel_info(AETHER_INFO_DTB, 0, NULL, 0) ==
              (int64_t)system_info.dtb_size);
        uint8_t header[8];
        check(aether_get_kernel_info(AETHER_INFO_DTB, 0, header, 4) == 4);
        check(aether_get_kernel_info(AETHER_INFO_DTB, 4, header + 4, 4) == 4);
        check(header[0] == 0xd0 && header[1] == 0x0d && header[2] == 0xfe &&
              header[3] == 0xed);
        check(((uint64_t)header[4] << 24 | (uint64_t)header[5] << 16 |
               (uint64_t)header[6] << 8 | header[7]) == system_info.dtb_size);
        check(aether_get_kernel_info(AETHER_INFO_DTB, system_info.dtb_size,
                                     NULL, 0) == 0);
        check(aether_get_kernel_info(AETHER_INFO_DTB, system_info.dtb_size + 1,
                                     NULL, 0) == AETHER_INVALID);
    } else {
        check(system_info.firmware_source == AETHER_FIRMWARE_ACPI);
        check(system_info.dtb_size == 0);
        check(aether_get_kernel_info(AETHER_INFO_DTB, 0, NULL, 0) ==
              AETHER_NOT_FOUND);
    }
    check(aether_get_kernel_info(AETHER_INFO_BASIC, 0, (void *)TEST_TEXT,
                                 sizeof(system_info)) == AETHER_DENIED);
    check(aether_get_kernel_info(AETHER_INFO_BASIC, 0, (void *)UINT64_MAX,
                                 sizeof(system_info)) < 0);
    check(aether_get_kernel_info(UINT64_MAX, 0, NULL, 0) ==
          AETHER_NOT_SUPPORTED);
    atomic_store_explicit(&results->stage, 1, memory_order_release);
    check(aether_call6(0xffff, 0, 0, 0, 0, 0, 0) == AETHER_NOT_SUPPORTED);
    check(aether_clock(AETHER_CLOCK_RTC) > 0);
    uint64_t highest_page = system_info.user_address_limit - AETHER_PAGE_SIZE;
    int64_t boundary_memory = aether_memory_create(
        AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    check(boundary_memory > 0);
    check(aether_map_fixed(0, highest_page, (uint64_t)boundary_memory, 0,
                           AETHER_PAGE_SIZE,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    volatile uint64_t *boundary = (void *)(uintptr_t)highest_page;
    boundary[0] = UINT64_C(0x5a0123456789abcd);
    boundary[AETHER_PAGE_SIZE / sizeof(uint64_t) - 1] = highest_page;
    check(boundary[0] == UINT64_C(0x5a0123456789abcd) &&
          boundary[AETHER_PAGE_SIZE / sizeof(uint64_t) - 1] == highest_page);
    check(aether_map_fixed(0, system_info.user_address_limit,
                           (uint64_t)boundary_memory, 0, AETHER_PAGE_SIZE,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) ==
          AETHER_INVALID);
    check(aether_unmap(0, highest_page, AETHER_PAGE_SIZE) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)boundary_memory) == AETHER_OK);
    check(aether_destroy_handle(0) == AETHER_BAD_HANDLE);
    check(aether_thread_create((void *)UINT64_MAX) < 0);
    check(aether_log_print(AETHER_LOG_INFO, (void *)UINT64_MAX, 1) < 0);
    check(aether_log_stream(AETHER_LOG_INFO, (void *)UINT64_MAX, 1) < 0);
    check(aether_log_stream(AETHER_LOG_INFO, "", AETHER_LOG_LIMIT + 1U) ==
          AETHER_INVALID);
    check(aether_log_stream((enum aether_log_level)(AETHER_LOG_ERROR + 1), "",
                            0) == AETHER_INVALID);
    check(aether_call6(AETHER_SYS_LOG_PRINT, AETHER_LOG_INFO, 0, 0,
                       AETHER_LOG_RECORD_ONLY | AETHER_LOG_STREAM, 0,
                       0) == AETHER_INVALID);
    check(aether_log_stream(AETHER_LOG_INFO, "KTEST stream ", 13) == AETHER_OK);
    check(aether_log_stream(AETHER_LOG_INFO, "continuation\n", 13) ==
          AETHER_OK);
    check(aether_memory_create(4096, AETHER_PROT_WRITE | AETHER_PROT_EXECUTE) ==
          AETHER_INVALID);
    aether_handle_t handles[TEST_WORKERS];
    for (unsigned int index = 0; index < TEST_WORKERS; ++index) {
        int64_t handle =
            create((uintptr_t)worker, index,
                   index == TEST_WORKERS - 1 ? results->cpus - 1 : 0, index);
        check(handle > 0);
        handles[index] = (uint64_t)handle;
        check(aether_unblock_thread(handles[index]) == AETHER_OK);
    }
    atomic_store_explicit(&results->stage, 2, memory_order_release);
    int64_t started = aether_clock(AETHER_CLOCK_MONOTONIC);
    while (aether_clock(AETHER_CLOCK_MONOTONIC) - started <
           INT64_C(120000000)) {
    }
    for (unsigned int index = 0; index < TEST_WORKERS; ++index)
        check(atomic_load_explicit(&results->counters[index],
                                   memory_order_relaxed) > 0);
    check(aether_block_thread(handles[TEST_WORKERS - 1]) == AETHER_OK);
    struct aether_registers registers;
    check(aether_get_registers(handles[TEST_WORKERS - 1], &registers) ==
          AETHER_OK);
    uint64_t counter = atomic_load_explicit(
        &results->counters[TEST_WORKERS - 1], memory_order_relaxed);
    check(aether_yield() == AETHER_OK);
    check(counter == atomic_load_explicit(&results->counters[TEST_WORKERS - 1],
                                          memory_order_relaxed));
    registers.flags = UINT64_MAX;
    check(aether_set_registers(handles[TEST_WORKERS - 1], &registers) ==
          AETHER_INVALID);
    registers.flags = 0;
    registers.pc = (uintptr_t)redirected;
    registers.tls = 0xabcdef;
    check(aether_set_registers(handles[TEST_WORKERS - 1], &registers) ==
          AETHER_OK);
    check(aether_unblock_thread(handles[TEST_WORKERS - 1]) == AETHER_OK);
    atomic_store_explicit(&results->stop, 1, memory_order_release);
    check(test_vectors(1000) == 0);
    atomic_store_explicit(&results->stage, 3, memory_order_release);
    for (unsigned int index = 0; index < TEST_WORKERS; ++index) {
        struct aether_thread_info info = wait_dead(handles[index]);
        check(info.exit_reason == AETHER_EXIT_NORMAL && info.switches > 0);
        check(aether_get_registers(handles[index], &registers) == AETHER_OK);
        check(aether_unblock_thread(handles[index]) == AETHER_CLOSED);
        check(aether_destroy_handle(handles[index]) == AETHER_OK);
    }
    check(atomic_load_explicit(&results->redirected, memory_order_acquire) ==
          1);
    fault_test((uintptr_t)test_fault_readonly, 0);
    fault_test((uintptr_t)test_fault_kernel, 1);
    fault_test(TEST_SHARED, 2);
    atomic_store_explicit(&results->stage, 4, memory_order_release);
    int64_t memory =
        aether_memory_create(4096, AETHER_PROT_READ | AETHER_PROT_WRITE);
    check(memory > 0);
    check(aether_map_fixed(0, 0x300000, (uint64_t)memory, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) == AETHER_OK);
    check(aether_memory_seal((uint64_t)memory) == AETHER_BUSY);
    for (size_t index = 0;
         index < (size_t)(test_payload_end - test_payload_start); ++index)
        ((uint8_t *)0x300000)[index] = test_payload_start[index];
    check(aether_unmap(0, 0x300000, 4096) == AETHER_OK);
    check(aether_memory_seal((uint64_t)memory) == AETHER_OK);
    check(aether_map_fixed(0, 0x300000, (uint64_t)memory, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_WRITE) ==
          AETHER_DENIED);
    check(aether_map_fixed(0, 0x300000, (uint64_t)memory, 0, 4096,
                           AETHER_PROT_READ | AETHER_PROT_EXECUTE) ==
          AETHER_OK);
    int64_t executable = create(0x300000, 0, AETHER_CPU_ANY, 0);
    check(executable > 0 &&
          aether_unblock_thread((uint64_t)executable) == AETHER_OK);
    struct aether_thread_info execution = wait_dead((uint64_t)executable);
    check(execution.exit_reason == AETHER_EXIT_NORMAL &&
          execution.exit_code == 91);
    check(aether_destroy_handle((uint64_t)executable) == AETHER_OK);
    check(aether_unmap(0, 0x300000, 4096) == AETHER_OK);
    check(aether_destroy_handle((uint64_t)memory) == AETHER_OK);
    atomic_store_explicit(&results->stage, 5, memory_order_release);
    lifecycle_tests();
    atomic_store_explicit(&results->stage, 6, memory_order_release);
    ipc_tests();
    futex_tests();
    interrupt_tests();
    atomic_store_explicit(&results->done, 1, memory_order_release);
    aether_thread_exit(0);
}
