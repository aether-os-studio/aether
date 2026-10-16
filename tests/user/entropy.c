#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/image.h>
#include <aether/info.h>
#include <aether/process.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

#define WORKERS 4U
static uint64_t initial[AETHER_EXEC_INITIAL_SIZE / sizeof(uint64_t)];
static uint8_t stacks[WORKERS][16384] __attribute__((aligned(16)));
static atomic_uint errors;
static atomic_uint busy;

static int64_t random_read(void *bytes, size_t length) {
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(30000000000);
    int64_t result;
    do {
        result = aether_get_kernel_info(AETHER_INFO_RANDOM, 0, bytes, length);
        if (result != AETHER_BUSY)
            return result;
        atomic_fetch_add_explicit(&busy, 1, memory_order_relaxed);
        (void)aether_yield();
    } while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    return AETHER_TIMED_OUT;
}

static void worker(uint64_t argument) {
    (void)argument;
    uint8_t previous[AETHER_INFO_RANDOM_MAX] = {0};
    uint8_t bytes[AETHER_INFO_RANDOM_MAX];
    for (unsigned int round = 0; round < 8; ++round) {
        if (random_read(bytes, sizeof(bytes)) != sizeof(bytes) ||
            memcmp(previous, bytes, sizeof(bytes)) == 0) {
            atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
            break;
        }
        memcpy(previous, bytes, sizeof(bytes));
    }
    aether_thread_exit(0);
}

static int initial_stack(const struct aether_kernel_info *info) {
    const char *argv[] = {"entropy-check", "argument"};
    const char *envp[] = {"TEST=entropy"};
    struct aether_spawn_options options = {.abi = AETHER_EXEC_SYSV,
                                           .argv = argv,
                                           .argument_count = 2,
                                           .envp = envp,
                                           .environment_count = 1};
    struct aether_image image = {.entry = 0x10000};
    struct aether_stack_layout layout;
    uint64_t top = (uintptr_t)initial + sizeof(initial);
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(30000000000);
    int result;
    do {
        result = aether_initial_stack(initial, sizeof(initial), top,
                                      "/tests/entropy.elf", &options, &image,
                                      info, 0, 0, &layout);
        if (result != AETHER_BUSY)
            break;
        (void)aether_yield();
    } while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (result != AETHER_OK)
        return result;
    /* The table is a target's own, so its words are the size of a pointer. */
    if ((layout.pointer & 15) != 0 || *(uintptr_t *)layout.pointer != 2 ||
        layout.argument_count != 2 || layout.environment_count != 1)
        return AETHER_FAULT;
    const uintptr_t *auxv = (void *)layout.auxv;
    for (size_t entry = 0; entry < 16 && auxv[entry * 2] != 0; ++entry) {
        if (auxv[entry * 2] != 25)
            continue;
        uintptr_t address = auxv[entry * 2 + 1];
        if (address < (uintptr_t)initial || address > top - 16)
            return AETHER_FAULT;
        uint8_t zeros[16] = {0};
        return memcmp((const void *)address, zeros, sizeof(zeros)) != 0
                   ? AETHER_OK
                   : AETHER_FAULT;
    }
    return AETHER_NOT_FOUND;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    (void)bootstrap;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return AETHER_FAULT;
    uint8_t bytes[AETHER_INFO_RANDOM_MAX];
    if (aether_get_kernel_info(AETHER_INFO_RANDOM, 1, bytes, 1) !=
            AETHER_INVALID ||
        aether_get_kernel_info(AETHER_INFO_RANDOM, 0, bytes,
                               sizeof(bytes) + 1) != AETHER_INVALID)
        return AETHER_FAULT;
    int64_t result = random_read(bytes, sizeof(bytes));
    if (result == AETHER_NOT_SUPPORTED) {
        if (initial_stack(&info) != AETHER_NOT_SUPPORTED)
            return AETHER_FAULT;
        const char absent[] =
            "entropy: absent source rejected; no AT_RANDOM fabricated";
        (void)aether_log_print(AETHER_LOG_INFO, absent, sizeof(absent) - 1);
        return AETHER_OK;
    }
    if (result != sizeof(bytes) || random_read(bytes, 0) != 0 ||
        random_read(bytes, 1) != 1 || random_read(bytes, 16) != 16)
        return AETHER_FAULT;
    if (info.online_cpu_count == 0)
        return AETHER_FAULT;
    aether_handle_t threads[WORKERS];
    for (size_t index = 0; index < WORKERS; ++index) {
        struct aether_thread_options options = {
            .entry = (uintptr_t)worker,
            .stack = aether_thread_entry_stack((uintptr_t)stacks[index] +
                                               sizeof(stacks[index])),
            .cpu = (uint32_t)(index % info.online_cpu_count)};
        result = aether_thread_create(&options);
        if (result < 0)
            return (int)result;
        threads[index] = (uint64_t)result;
        if (aether_unblock_thread(threads[index]) != AETHER_OK)
            return AETHER_FAULT;
    }
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(30000000000);
    for (size_t index = 0; index < WORKERS; ++index) {
        struct aether_thread_info thread;
        do {
            if (aether_thread_info(threads[index], &thread) != AETHER_OK ||
                aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                return AETHER_FAULT;
            (void)aether_yield();
        } while (thread.state != AETHER_THREAD_DEAD);
        if (thread.exit_code != 0 ||
            aether_destroy_handle(threads[index]) != AETHER_OK)
            return AETHER_FAULT;
    }
    if (atomic_load_explicit(&errors, memory_order_relaxed) != 0 ||
        initial_stack(&info) != AETHER_OK)
        return AETHER_FAULT;
    char command_line[64] = {0};
    result = aether_get_kernel_info(AETHER_INFO_CMDLINE, 0, command_line,
                                    sizeof(command_line) - 1);
    if (result < 0)
        return (int)result;
    if (result == sizeof("entropy-throttled") - 1 &&
        memcmp(command_line, "entropy-throttled", (size_t)result) == 0) {
        if (atomic_load_explicit(&busy, memory_order_relaxed) == 0)
            return AETHER_FAULT;
        const char throttled[] =
            "entropy: throttled short completions and retry passed";
        (void)aether_log_print(AETHER_LOG_INFO, throttled,
                               sizeof(throttled) - 1);
    }
    const char success[] =
        "entropy: bounded reads, SMP and SysV AT_RANDOM passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return AETHER_OK;
}
