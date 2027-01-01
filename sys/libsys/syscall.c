#include <aether/syscall.h>
#include <aether/ipc.h>
#include <aether/cpu.h>
#include <aether/info.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

int64_t aether_memory_view(aether_handle_t source, size_t source_offset,
                           size_t file_size, size_t total, size_t prefix,
                           uint32_t protections) {
    return aether_call6(AETHER_SYS_MEMORY_VIEW, source, source_offset,
                        file_size, total, prefix, protections);
}

int aether_sync_code(void) {
    return (int)aether_call6(AETHER_SYS_SYNC_CODE, 0, 0, 0, 0, 0, 0);
}

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *buffer,
                               size_t capacity) {
    return aether_call6(AETHER_SYS_GET_KERNEL_INFO, selector, offset,
                        (uintptr_t)buffer, capacity, 0, 0);
}

uint32_t aether_online_cpus(void) {
    static _Atomic uint32_t cached;
    uint32_t count = atomic_load_explicit(&cached, memory_order_acquire);
    if (count == 0) {
        struct aether_kernel_info info;
        int64_t result =
            aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info));
        count = result == sizeof(info) && info.online_cpu_count != 0
                    ? info.online_cpu_count
                    : 1;
        atomic_store_explicit(&cached, count, memory_order_release);
    }
    return count;
}

int64_t aether_clock(enum aether_clock clock) {
    return aether_call6(AETHER_SYS_CLOCK, (uint64_t)clock, 0, 0, 0, 0, 0);
}
int64_t aether_handle_space_create(void) {
    return aether_call6(AETHER_SYS_HANDLE_SPACE_CREATE, 0, 0, 0, 0, 0, 0);
}
int64_t aether_address_space_create(void) {
    return aether_call6(AETHER_SYS_ADDRESS_SPACE_CREATE, 0, 0, 0, 0, 0, 0);
}
int64_t aether_memory_create(size_t size, uint32_t protections) {
    return aether_call6(AETHER_SYS_MEMORY_CREATE, size, protections, 0, 0, 0,
                        0);
}
int64_t aether_memory_create_shared(size_t size, uint32_t protections) {
    return aether_call6(AETHER_SYS_MEMORY_CREATE, size, protections,
                        AETHER_MEMORY_SHARED, 0, 0, 0);
}
int aether_memory_busy(aether_handle_t memory) {
    return (int)aether_call6(AETHER_SYS_MEMORY_BUSY, memory, 0, 0, 0, 0, 0);
}

int aether_memory_same(aether_handle_t first, aether_handle_t second) {
    return (int)aether_call6(AETHER_SYS_MEMORY_SAME, first, second, 0, 0, 0, 0);
}

int aether_memory_resize(aether_handle_t memory, size_t size) {
    return (int)aether_call6(AETHER_SYS_MEMORY_RESIZE, memory, size, 0, 0, 0,
                             0);
}
int aether_memory_pager(aether_handle_t memory, aether_handle_t channel,
                        uint64_t cookie) {
    return (int)aether_call6(AETHER_SYS_MEMORY_PAGER, memory, channel, cookie,
                             0, 0, 0);
}

int aether_memory_ready(aether_handle_t memory, uint64_t index,
                        uint64_t count) {
    return (int)aether_call6(AETHER_SYS_MEMORY_READY, memory, index, count, 0,
                             0, 0);
}

int aether_memory_copy(aether_handle_t source, uint64_t source_offset,
                       aether_handle_t destination, uint64_t destination_offset,
                       size_t length) {
    return (int)aether_call6(AETHER_SYS_MEMORY_COPY, source, source_offset,
                             destination, destination_offset, length, 0);
}
int aether_memory_read(aether_handle_t memory, uint64_t offset,
                       void *destination, size_t length) {
    return (int)aether_call6(AETHER_SYS_MEMORY_READ, memory, offset,
                             (uintptr_t)destination, length, 0, 0);
}
int aether_memory_write(aether_handle_t memory, uint64_t offset,
                        const void *source, size_t length) {
    return (int)aether_call6(AETHER_SYS_MEMORY_WRITE, memory, offset,
                             (uintptr_t)source, length, 0, 0);
}
int aether_program_replace(const struct aether_thread_options *options) {
    return (int)aether_call6(AETHER_SYS_PROGRAM_REPLACE, (uintptr_t)options, 0,
                             0, 0, 0, 0);
}

int64_t aether_thread_create(const struct aether_thread_options *options) {
    return aether_call6(AETHER_SYS_THREAD_CREATE, (uintptr_t)options, 0, 0, 0,
                        0, 0);
}
int aether_thread_clone(aether_handle_t source,
                        struct aether_thread_clone_result *result) {
    return (int)aether_call6(AETHER_SYS_THREAD_CLONE, source, (uintptr_t)result,
                             0, 0, 0, 0);
}
int aether_destroy_handle(aether_handle_t handle) {
    int result =
        (int)aether_call6(AETHER_SYS_DESTROY_HANDLE, handle, 0, 0, 0, 0, 0);
    if (result == AETHER_OK)
        aether_channel_handle_destroyed(handle);
    return result;
}
int64_t aether_duplicate_handle(aether_handle_t handle,
                                aether_handle_t destination, uint32_t rights) {
    return aether_call6(AETHER_SYS_DUPLICATE_HANDLE, handle, destination,
                        rights, 0, 0, 0);
}
int64_t aether_map(const struct aether_map_options *options) {
    return aether_call6(AETHER_SYS_MAP, (uintptr_t)options, 0, 0, 0, 0, 0);
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       size_t offset, size_t length, uint32_t protections) {
    const struct aether_map_options options = {.version =
                                                   AETHER_MAP_OPTIONS_VERSION,
                                               .address_space = space,
                                               .memory = memory,
                                               .offset = offset,
                                               .length = length,
                                               .protections = protections};
    return aether_map(&options);
}
int aether_map_fixed(aether_handle_t space, uint64_t address,
                     aether_handle_t memory, size_t offset, size_t length,
                     uint32_t protections) {
    const struct aether_map_options options = {.version =
                                                   AETHER_MAP_OPTIONS_VERSION,
                                               .flags = AETHER_MAP_FIXED,
                                               .address_space = space,
                                               .memory = memory,
                                               .hint = address,
                                               .offset = offset,
                                               .length = length,
                                               .protections = protections};
    int64_t result = aether_map(&options);
    return result < 0                    ? (int)result
           : (uint64_t)result == address ? AETHER_OK
                                         : AETHER_INVALID;
}
int aether_unmap(aether_handle_t space, uint64_t address, size_t length) {
    return (int)aether_call6(AETHER_SYS_UNMAP, space, address, length, 0, 0, 0);
}
int aether_remap(aether_handle_t space, uint64_t address,
                 aether_handle_t memory, size_t offset, size_t length,
                 uint32_t protections) {
    return (int)aether_call6(AETHER_SYS_REMAP, space, address, memory, offset,
                             length, protections);
}
int aether_protect(aether_handle_t space, uint64_t address, size_t length,
                   uint32_t protections) {
    return (int)aether_call6(AETHER_SYS_PROTECT, space, address, length,
                             protections, 0, 0);
}
int aether_mincore(aether_handle_t space, uint64_t address, size_t length,
                   unsigned char *vector) {
    return (int)aether_call6(AETHER_SYS_MINCORE, space, address, length,
                             (uintptr_t)vector, 0, 0);
}
int aether_discard(aether_handle_t space, uint64_t address, size_t length) {
    return (int)aether_call6(AETHER_SYS_DISCARD, space, address, length, 0, 0,
                             0);
}
int aether_get_registers(aether_handle_t thread,
                         struct aether_registers *registers) {
    return (int)aether_call6(AETHER_SYS_GET_REGISTERS, thread,
                             (uintptr_t)registers, 0, 0, 0, 0);
}
int aether_set_registers(aether_handle_t thread,
                         const struct aether_registers *registers) {
    return (int)aether_call6(AETHER_SYS_SET_REGISTERS, thread,
                             (uintptr_t)registers, 0, 0, 0, 0);
}
int aether_block_thread(aether_handle_t thread) {
    return (int)aether_call6(AETHER_SYS_BLOCK_THREAD, thread, 0, 0, 0, 0, 0);
}
int aether_unblock_thread(aether_handle_t thread) {
    return (int)aether_call6(AETHER_SYS_UNBLOCK_THREAD, thread, 0, 0, 0, 0, 0);
}
int aether_stop_thread(aether_handle_t thread, int64_t code) {
    return (int)aether_call6(AETHER_SYS_STOP_THREAD, thread, (uint64_t)code, 0,
                             0, 0, 0);
}
int aether_stop_program(aether_handle_t anchor, int64_t code) {
    return (int)aether_call6(AETHER_SYS_STOP_PROGRAM, anchor, (uint64_t)code, 0,
                             0, 0, 0);
}
int64_t aether_program_thread(aether_handle_t anchor, uint64_t identifier) {
    return aether_call6(AETHER_SYS_PROGRAM_THREAD, anchor, identifier, 0, 0, 0,
                        0);
}
int64_t aether_program_thread_at(aether_handle_t anchor, uint64_t index) {
    return aether_call6(AETHER_SYS_PROGRAM_THREAD_AT, anchor, index, 0, 0, 0,
                        0);
}
int aether_pause_program(aether_handle_t anchor) {
    return (int)aether_call6(AETHER_SYS_PAUSE_PROGRAM, anchor, 0, 0, 0, 0, 0);
}
int aether_resume_program(aether_handle_t anchor) {
    return (int)aether_call6(AETHER_SYS_RESUME_PROGRAM, anchor, 0, 0, 0, 0, 0);
}
int aether_wait_programs(const aether_handle_t *anchors, size_t count,
                         const struct aether_futex_wait *words, size_t n_words,
                         uint64_t deadline) {
    return (int)aether_call6(AETHER_SYS_WAIT_PROGRAMS, (uintptr_t)anchors,
                             count, deadline, (uintptr_t)words, n_words, 0);
}

int aether_wait_thread(aether_handle_t thread, uint64_t deadline) {
    return (int)aether_call6(AETHER_SYS_WAIT_THREAD, thread, deadline, 0, 0, 0,
                             0);
}

int aether_program_info(aether_handle_t anchor,
                        struct aether_program_info *info) {
    return (int)aether_call6(AETHER_SYS_PROGRAM_INFO, anchor, (uintptr_t)info,
                             0, 0, 0, 0);
}
_Noreturn void aether_thread_exit(int64_t code) {
    (void)aether_call6(AETHER_SYS_THREAD_EXIT, (uint64_t)code, 0, 0, 0, 0, 0);
    for (;;) {
    }
}
int aether_yield(void) {
    return (int)aether_call6(AETHER_SYS_YIELD, 0, 0, 0, 0, 0, 0);
}
int aether_thread_info(aether_handle_t thread,
                       struct aether_thread_info *info) {
    return (int)aether_call6(AETHER_SYS_THREAD_INFO, thread, (uintptr_t)info, 0,
                             0, 0, 0);
}
int aether_thread_set_tls(uint64_t pointer) {
    return (int)aether_call6(AETHER_SYS_THREAD_SET_TLS, pointer, 0, 0, 0, 0, 0);
}
#if defined(__x86_64__)
/* Aether sets CR4.FSGSBASE on CPUs advertising the instructions. Avoid
 * serializing on CPUID again when switching between application threads. */
static bool user_base_registers(void) {
    static _Atomic int available;
    int state = atomic_load_explicit(&available, memory_order_relaxed);
    if (!state) {
        unsigned int a, b, c, d;
        state = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & 1) ? 1 : -1;
        atomic_store_explicit(&available, state, memory_order_relaxed);
    }
    return state > 0;
}
#endif

int64_t aether_thread_pointer(uint32_t operation, uint64_t pointer) {
#if defined(__x86_64__)
    if (!pointer &&
        (operation == AETHER_THREAD_READ_TLS ||
         operation == AETHER_THREAD_READ_AUX) &&
        user_base_registers()) {
        int64_t base;
        if (operation == AETHER_THREAD_READ_TLS)
            __asm__ volatile("rdfsbase %0" : "=r"(base));
        else
            __asm__ volatile("rdgsbase %0" : "=r"(base));
        return base;
    }
#endif
    return aether_call6(AETHER_SYS_THREAD_POINTER, operation, pointer, 0, 0, 0,
                        0);
}
int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length) {
    return (int)aether_call6(AETHER_SYS_LOG_PRINT, (uint64_t)level,
                             (uintptr_t)message, length, 0, 0, 0);
}
int aether_log_record(const char *message, size_t length) {
    return (int)aether_call6(AETHER_SYS_LOG_PRINT, AETHER_LOG_INFO,
                             (uintptr_t)message, length, AETHER_LOG_RECORD_ONLY,
                             0, 0);
}
int aether_log_stream(enum aether_log_level level, const char *message,
                      size_t length) {
    return (int)aether_call6(AETHER_SYS_LOG_PRINT, (uint64_t)level,
                             (uintptr_t)message, length, AETHER_LOG_STREAM, 0,
                             0);
}
_Noreturn void aether_log_panic(const char *message, size_t length) {
    (void)aether_call6(AETHER_SYS_LOG_PANIC, (uintptr_t)message, length, 0, 0,
                       0, 0);
    for (;;) {
    }
}
int aether_memory_seal(aether_handle_t memory) {
    return (int)aether_call6(AETHER_SYS_MEMORY_SEAL, memory, 0, 0, 0, 0, 0);
}

int aether_futex_wait(const uint32_t *word, uint32_t expected,
                      uint64_t deadline) {
    return (int)aether_call6(AETHER_SYS_FUTEX_WAIT, (uintptr_t)word, expected,
                             deadline, 0, 0, 0);
}

int aether_futex_wait_many(const struct aether_futex_wait *words, size_t count,
                           uint64_t deadline) {
    if (!count)
        return AETHER_INVALID;
    return (int)aether_call6(AETHER_SYS_WAIT_SOURCES, 0, 0, deadline,
                             (uintptr_t)words, count, 0);
}

int64_t aether_futex_guard(uint32_t *word) {
    return aether_call6(AETHER_SYS_FUTEX_GUARD, (uintptr_t)word, 0, 0, 0, 0, 0);
}

int64_t aether_futex_wake(const uint32_t *word, uint32_t count) {
    return aether_call6(AETHER_SYS_FUTEX_WAKE, (uintptr_t)word, count, 0, 0, 0,
                        0);
}

AETHER_NORETURN void aether_system_shutdown(void) {
    (void)aether_call6(AETHER_SYS_SYSTEM_SHUTDOWN, 0, 0, 0, 0, 0, 0);
    for (;;)
        (void)aether_yield();
}

AETHER_NORETURN void aether_program_exit(int64_t code) {
    (void)aether_call6(AETHER_SYS_PROGRAM_EXIT, (uint64_t)code, 0, 0, 0, 0, 0);
    for (;;)
        (void)aether_yield();
}

int aether_program_next(uint64_t after, struct aether_program_sample *sample) {
    return (int)aether_call6(AETHER_SYS_PROGRAM_NEXT, after, (uintptr_t)sample,
                             0, 0, 0, 0);
}

int aether_program_control(uint64_t id, uint32_t action, int64_t code) {
    return (int)aether_call6(AETHER_SYS_PROGRAM_CONTROL, id, action,
                             (uint64_t)code, 0, 0, 0);
}
