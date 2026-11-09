#include <aether/cpu.h>
#include <aether/boot.h>
#include <aether/io.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <cdev-server.h>
#include <os-interface.h>

NvU64 os_page_size = AETHER_PAGE_SIZE;
NvU64 os_max_page_size = AETHER_PAGE_SIZE;
NvU64 os_page_mask = ~((NvU64)AETHER_PAGE_SIZE - 1U);
NvU8 os_page_shift = (NvU8)__builtin_ctzll(AETHER_PAGE_SIZE);
NvBool os_cc_enabled = NV_FALSE;
NvBool os_cc_sev_snp_enabled = NV_FALSE;
NvBool os_cc_sme_enabled = NV_FALSE;
NvBool os_cc_snp_vtom_enabled = NV_FALSE;
NvBool os_cc_tdx_enabled = NV_FALSE;
NvBool os_dma_buf_enabled = NV_FALSE;
NvBool os_imex_channel_is_supported = NV_FALSE;

NvBool NV_API_CALL os_is_isr(void) { return NV_FALSE; }
NvBool NV_API_CALL os_semaphore_may_sleep(void) { return NV_TRUE; }
NvBool NV_API_CALL os_is_vgx_hyper(void) { return NV_FALSE; }
NvBool NV_API_CALL os_is_grid_supported(void) { return NV_FALSE; }
NvU32 NV_API_CALL os_get_grid_csp_support(void) { return 0; }
NvBool NV_API_CALL os_supports_kernel_suspend_notifiers(void) {
    return NV_FALSE;
}

/* RM executes with the native device service's authority. */
NvBool NV_API_CALL os_is_administrator(void) { return NV_TRUE; }
NvBool NV_API_CALL os_check_access(RsAccessRight right) {
    (void)right;
    return NV_FALSE;
}

NV_STATUS NV_API_CALL os_get_euid(NvU32 *uid) {
    if (uid == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *uid = 0;
    return NV_OK;
}

NvU32 NV_API_CALL os_get_current_process_flags(void) {
    return OS_CURRENT_PROCESS_FLAG_NONE;
}

NvBool NV_API_CALL os_is_init_ns(void) { return NV_TRUE; }

void *NV_API_CALL os_get_pid_info(void) {
    NvU32 *identifier = umalloc(sizeof(*identifier));
    if (identifier != NULL)
        *identifier = os_get_current_process();
    return identifier;
}

void NV_API_CALL os_put_pid_info(void *identifier) { ufree(identifier); }

NV_STATUS NV_API_CALL os_find_ns_pid(void *identifier, NvU32 *output) {
    if (identifier == NULL || output == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *output = *(const NvU32 *)identifier;
    return *output != 0 ? NV_OK : NV_ERR_OBJECT_NOT_FOUND;
}

NV_STATUS NV_API_CALL os_get_version_info(os_version_info *info) {
    if (info == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    *info = (os_version_info){.os_build_number = AETHER_INFO_ABI_VERSION,
                              .os_build_version_str = "Aether",
                              .os_build_date_plus_str = __DATE__ " " __TIME__};
    return NV_OK;
}

NvU64 NV_API_CALL os_get_monotonic_tick_resolution_ns(void) { return 1; }

NvU64 NV_API_CALL os_get_reclaimable_memory_usage(void) {
    /* Native allocations return directly to the kernel; no page cache exists.
     */
    return 0;
}

NvU8 NV_API_CALL os_io_read_byte(NvU32 port) {
    return port <= UINT16_MAX && aether_io_ports_available()
               ? aether_io_read8((uint16_t)port)
               : UINT8_MAX;
}

NvU16 NV_API_CALL os_io_read_word(NvU32 port) {
    return port <= UINT16_MAX && aether_io_ports_available()
               ? aether_io_read16((uint16_t)port)
               : UINT16_MAX;
}

NvU32 NV_API_CALL os_io_read_dword(NvU32 port) {
    return port <= UINT16_MAX && aether_io_ports_available()
               ? aether_io_read32((uint16_t)port)
               : UINT32_MAX;
}

void NV_API_CALL os_io_write_byte(NvU32 port, NvU8 value) {
    if (port <= UINT16_MAX && aether_io_ports_available())
        aether_io_write8((uint16_t)port, value);
}

void NV_API_CALL os_io_write_word(NvU32 port, NvU16 value) {
    if (port <= UINT16_MAX && aether_io_ports_available())
        aether_io_write16((uint16_t)port, value);
}

void NV_API_CALL os_io_write_dword(NvU32 port, NvU32 value) {
    if (port <= UINT16_MAX && aether_io_ports_available())
        aether_io_write32((uint16_t)port, value);
}

NV_STATUS NV_API_CALL os_device_vm_present(void) {
    return NV_ERR_NOT_SUPPORTED;
}

NV_STATUS NV_API_CALL os_get_system_time(NvU32 *seconds, NvU32 *microseconds) {
    if (seconds == NULL || microseconds == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    int64_t time = aether_clock(AETHER_CLOCK_REALTIME);
    if (time < 0)
        return NV_ERR_OPERATING_SYSTEM;
    *seconds = (NvU32)((uint64_t)time / UINT64_C(1000000000));
    *microseconds = (NvU32)((uint64_t)time % UINT64_C(1000000000) / 1000U);
    return NV_OK;
}

NvU64 NV_API_CALL os_get_monotonic_time_ns(void) {
    int64_t time = aether_clock(AETHER_CLOCK_MONOTONIC);
    return time >= 0 ? (NvU64)time : 0;
}

NvU64 NV_API_CALL os_get_monotonic_time_ns_hr(void) {
    return os_get_monotonic_time_ns();
}

static NV_STATUS delay(NvU64 nanoseconds) {
    static uint32_t wait_word;
    if (nanoseconds == 0)
        return NV_OK;
    int64_t time = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (time < 0 || nanoseconds > (uint64_t)INT64_MAX - (uint64_t)time)
        return NV_ERR_OPERATING_SYSTEM;
    uint64_t deadline = (uint64_t)time + nanoseconds;
    while ((uint64_t)time < deadline) {
        int result = aether_futex_wait(&wait_word, 0, deadline);
        if (result != AETHER_OK && result != AETHER_TIMED_OUT &&
            result != AETHER_INTERRUPTED && result != AETHER_BUSY)
            return NV_ERR_OPERATING_SYSTEM;
        time = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (time < 0)
            return NV_ERR_OPERATING_SYSTEM;
    }
    return NV_OK;
}

NV_STATUS NV_API_CALL os_delay(NvU32 milliseconds) {
    return delay((NvU64)milliseconds * 1000000U);
}

NV_STATUS NV_API_CALL os_delay_us(NvU32 microseconds) {
    return delay((NvU64)microseconds * 1000U);
}

NV_STATUS NV_API_CALL os_schedule(void) {
    return aether_yield() == AETHER_OK ? NV_OK : NV_ERR_OPERATING_SYSTEM;
}

NV_STATUS NV_API_CALL os_get_current_thread(NvU64 *out) {
    if (out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    struct aether_thread_info info;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &info) != AETHER_OK)
        return NV_ERR_OPERATING_SYSTEM;
    *out = info.identifier;
    return NV_OK;
}

NvU32 NV_API_CALL os_get_current_process(void) {
    /* RM ties clients to the program that made them, as Linux uses tgid. */
    uint64_t program = cdev_current_program();
    if (program != 0) {
        NvU32 folded = (NvU32)(program ^ (program >> 32));
        return folded != 0 ? folded : 1;
    }
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    struct aether_thread_info info;
    if (bootstrap == NULL || bootstrap->self == 0 ||
        aether_thread_info(bootstrap->self, &info) != AETHER_OK ||
        info.identifier == 0 || info.identifier > UINT32_MAX) {
        static const char message[] =
            "nvidia-open: native process identity unavailable";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    return (NvU32)info.identifier;
}

void NV_API_CALL os_get_current_process_name(char *name, NvU32 capacity) {
    if (name == NULL || capacity == 0)
        return;
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    const char *source = "nvidia-open";
    if (bootstrap != NULL && bootstrap->argument_count != 0 &&
        bootstrap->argv != 0) {
        const char *const *arguments = (const void *)(uintptr_t)bootstrap->argv;
        if (arguments[0] != NULL)
            source = arguments[0];
    }
    size_t length = strlen(source);
    if (length >= capacity)
        length = capacity - 1U;
    memcpy(name, source, length);
    name[length] = 0;
}

NvU32 NV_API_CALL os_get_cpu_count(void) { return aether_online_cpus(); }

NvU32 NV_API_CALL os_get_cpu_number(void) { return 0; }

NvU64 NV_API_CALL os_get_max_user_va(void) {
    struct aether_kernel_info info;
    return aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) ==
                   sizeof(info)
               ? info.user_address_limit
               : 0;
}

NV_STATUS NV_API_CALL os_get_random_bytes(NvU8 *out, NvU16 length) {
    if (length != 0 && out == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    size_t left = length;
    while (left != 0) {
        size_t take =
            left < AETHER_INFO_RANDOM_MAX ? left : AETHER_INFO_RANDOM_MAX;
        int64_t copied =
            aether_get_kernel_info(AETHER_INFO_RANDOM, 0, out, take);
        if (copied <= 0 || (uint64_t)copied > take)
            return NV_ERR_OPERATING_SYSTEM;
        out += (size_t)copied;
        left -= (size_t)copied;
    }
    return NV_OK;
}

void NV_API_CALL os_flush_cpu_write_combine_buffer(void) {
    aether_io_barrier();
}

void *NV_API_CALL os_mem_copy(void *destination, const void *source,
                              NvU32 size) {
    return memcpy(destination, source, size);
}

void *NV_API_CALL os_mem_set(void *destination, NvU8 value, NvU32 size) {
    return memset(destination, value, size);
}

NvS32 NV_API_CALL os_mem_cmp(const NvU8 *left, const NvU8 *right, NvU32 size) {
    return memcmp(left, right, size);
}

char *NV_API_CALL os_string_copy(char *destination, const char *source) {
    return memcpy(destination, source, strlen(source) + 1U);
}

NvU32 NV_API_CALL os_string_length(const char *text) {
    return (NvU32)strlen(text);
}

NvS32 NV_API_CALL os_string_compare(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return (NvU8)*left - (NvU8)*right;
}

static NvU32 digit(char character) {
    if (character >= '0' && character <= '9')
        return (NvU32)(character - '0');
    if (character >= 'a' && character <= 'z')
        return (NvU32)(character - 'a') + 10U;
    if (character >= 'A' && character <= 'Z')
        return (NvU32)(character - 'A') + 10U;
    return 36;
}

NvU32 NV_API_CALL os_strtoul(const char *text, char **end, NvU32 base) {
    /* Match Linux simple_strtoul: no leading whitespace or sign. */
    const char *cursor = text;
    NvU32 value = 0;
    if (base == 0) {
        base = 10;
        if (cursor[0] == '0') {
            base = 8;
            if ((cursor[1] == 'x' || cursor[1] == 'X') && digit(cursor[2]) < 16)
                base = 16;
        }
    }
    if (base >= 2 && base <= 36) {
        if (base == 16 && cursor[0] == '0' &&
            (cursor[1] == 'x' || cursor[1] == 'X'))
            cursor += 2;
        NvU32 next;
        while ((next = digit(*cursor)) < base) {
            value = value * base + next;
            ++cursor;
        }
    }
    if (end != NULL)
        *end = (char *)cursor;
    return value;
}
