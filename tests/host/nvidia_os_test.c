#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/os.c"

/* No cdev request is in flight, so RM falls back to the bootstrap identity. */
uint64_t cdev_current_program(void) { return 0; }
#include "../../drivers/gpu/nvidia-open/cgroup.c"

static uint64_t monotonic = 1000;
static unsigned int waits, barriers;
static int wait_error;
static bool clock_error, clock_error_after_wait, thread_error, yield_error;
static bool info_error, random_error, random_empty;
static size_t random_position;
static struct aether_bootstrap bootstrap = {.self = 55};
static bool missing_bootstrap;
static uint64_t process_id = 321;
static jmp_buf panic;
static size_t allocations;
static bool fail_allocation;
static bool ports_available = true;
static uint16_t port_number;
static NvU32 port_value;
static unsigned int port_calls;

bool aether_io_ports_available(void) { return ports_available; }
uint8_t aether_io_read8(uint16_t port) {
    ++port_calls;
    port_number = port;
    return (uint8_t)port_value;
}
uint16_t aether_io_read16(uint16_t port) {
    ++port_calls;
    port_number = port;
    return (uint16_t)port_value;
}
uint32_t aether_io_read32(uint16_t port) {
    ++port_calls;
    port_number = port;
    return port_value;
}
void aether_io_write8(uint16_t port, uint8_t value) {
    ++port_calls;
    port_number = port;
    port_value = value;
}
void aether_io_write16(uint16_t port, uint16_t value) {
    ++port_calls;
    port_number = port;
    port_value = value;
}
void aether_io_write32(uint16_t port, uint32_t value) {
    ++port_calls;
    port_number = port;
    port_value = value;
}

void *umalloc(size_t size) {
    if (fail_allocation)
        return NULL;
    void *memory = malloc(size);
    assert(memory != NULL);
    ++allocations;
    return memory;
}

void ufree(void *memory) {
    if (memory != NULL) {
        assert(allocations != 0);
        --allocations;
        free(memory);
    }
}

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    return missing_bootstrap ? NULL : &bootstrap;
}

_Noreturn void aether_log_panic(const char *message, size_t size) {
    assert(size != 0 && strstr(message, "identity unavailable") != NULL);
    longjmp(panic, 1);
}

int64_t aether_clock(enum aether_clock clock) {
    if (clock_error)
        return AETHER_NOT_SUPPORTED;
    if (clock == AETHER_CLOCK_REALTIME)
        return INT64_C(1700000000123456789);
    assert(clock == AETHER_CLOCK_MONOTONIC);
    return (int64_t)monotonic;
}

int aether_futex_wait(const uint32_t *word, uint32_t expected,
                      uint64_t deadline) {
    assert(*word == 0 && expected == 0 && deadline > monotonic);
    ++waits;
    if (wait_error != 0)
        return wait_error;
    if (clock_error_after_wait)
        clock_error = true;
    monotonic += (deadline - monotonic) / 2U + 1U;
    if (waits >= 4)
        monotonic = deadline;
    static const int results[] = {AETHER_OK, AETHER_INTERRUPTED,
                                  AETHER_TIMED_OUT, AETHER_BUSY};
    return results[(waits - 1U) % 4U];
}

int aether_yield(void) { return yield_error ? AETHER_CLOSED : AETHER_OK; }

int aether_thread_info(aether_handle_t thread, struct aether_thread_info *out) {
    assert(thread == AETHER_CURRENT_THREAD || thread == bootstrap.self);
    if (thread_error)
        return AETHER_NOT_FOUND;
    *out = (struct aether_thread_info){.identifier = UINT64_MAX - 1U, .cpu = 7};
    if (thread == bootstrap.self)
        out->identifier = process_id;
    return AETHER_OK;
}

uint32_t aether_online_cpus(void) { return 8; }

int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *out,
                               size_t size) {
    assert(offset == 0);
    if (info_error)
        return AETHER_FAULT;
    if (selector == AETHER_INFO_BASIC) {
        assert(size == sizeof(struct aether_kernel_info));
        *(struct aether_kernel_info *)out = (struct aether_kernel_info){
            .user_address_limit = UINT64_C(1) << 47};
        return (int64_t)size;
    }
    assert(selector == AETHER_INFO_RANDOM && size <= AETHER_INFO_RANDOM_MAX);
    if (random_error)
        return AETHER_BUSY;
    if (random_empty)
        return 0;
    size_t copied = size < 17 ? size : 17;
    for (size_t index = 0; index < copied; ++index)
        ((uint8_t *)out)[index] = (uint8_t)random_position++;
    return (int64_t)copied;
}

void aether_io_barrier(void) { ++barriers; }

static void clocks(void) {
    NvU32 seconds, microseconds;
    NvU64 thread;
    assert(os_get_system_time(&seconds, &microseconds) == NV_OK);
    assert(seconds == 1700000000 && microseconds == 123456);
    assert(os_get_system_time(NULL, &microseconds) == NV_ERR_INVALID_ARGUMENT);
    assert(os_get_monotonic_time_ns() == monotonic);
    assert(os_get_monotonic_time_ns_hr() == monotonic);
    uint64_t start = monotonic;
    assert(os_delay_us(13) == NV_OK && monotonic - start >= 13000 &&
           waits == 4);
    waits = 0;
    start = monotonic;
    assert(os_delay(4) == NV_OK && monotonic - start >= 4000000 && waits == 4);
    assert(os_delay(0) == NV_OK && os_delay_us(0) == NV_OK && waits == 4);
    wait_error = AETHER_FAULT;
    assert(os_delay(1) == NV_ERR_OPERATING_SYSTEM);
    wait_error = 0;
    clock_error_after_wait = true;
    assert(os_delay(1) == NV_ERR_OPERATING_SYSTEM);
    clock_error_after_wait = false;
    assert(os_delay(1) == NV_ERR_OPERATING_SYSTEM);
    assert(os_get_system_time(&seconds, &microseconds) ==
           NV_ERR_OPERATING_SYSTEM);
    assert(os_get_monotonic_time_ns() == 0);
    clock_error = false;
    monotonic = INT64_MAX - 100U;
    assert(os_delay_us(1) == NV_ERR_OPERATING_SYSTEM);
    assert(os_get_current_thread(&thread) == NV_OK &&
           thread == UINT64_MAX - 1U);
    assert(os_get_current_thread(NULL) == NV_ERR_INVALID_ARGUMENT);
    assert(os_get_cpu_count() == 8 && os_get_cpu_number() == 7);
    thread_error = true;
    assert(os_get_current_thread(&thread) == NV_ERR_OPERATING_SYSTEM);
    assert(os_get_cpu_number() == 0);
    assert(os_schedule() == NV_OK);
    yield_error = true;
    assert(os_schedule() == NV_ERR_OPERATING_SYSTEM);
    assert(os_get_max_user_va() == UINT64_C(1) << 47);
    info_error = true;
    assert(os_get_max_user_va() == 0);
    info_error = false;
}

static void random_bytes(void) {
    uint8_t bytes[1025];
    assert(os_get_random_bytes(NULL, 0) == NV_OK);
    assert(os_get_random_bytes(NULL, 1) == NV_ERR_INVALID_ARGUMENT);
    assert(os_get_random_bytes(bytes, sizeof(bytes)) == NV_OK);
    for (size_t index = 0; index < sizeof(bytes); ++index)
        assert(bytes[index] == (uint8_t)index);
    random_error = true;
    assert(os_get_random_bytes(bytes, sizeof(bytes)) ==
           NV_ERR_OPERATING_SYSTEM);
    random_error = false;
    random_empty = true;
    assert(os_get_random_bytes(bytes, sizeof(bytes)) ==
           NV_ERR_OPERATING_SYSTEM);
}

static void strings(void) {
    char text[32];
    assert(os_string_copy(text, "nvidia-open") == text);
    assert(os_string_length(text) == 11);
    assert(os_string_compare(text, "nvidia-open") == 0);
    assert(os_string_compare("a", "ab") < 0 && os_string_compare("b", "a") > 0);
    assert(os_string_compare("\xff", "\x01") > 0);
    assert(os_mem_set(text, 0, sizeof(text)) == text);
    assert(os_mem_copy(text, "hello", 6) == text);
    assert(os_mem_cmp((NvU8 *)text, (const NvU8 *)"hello", 6) == 0);
    static const struct {
        const char *text;
        NvU32 base, value;
        size_t consumed;
    } cases[] = {
        {"0xffz", 0, 255, 4}, {"0X12", 16, 18, 4}, {"0779", 0, 63, 3},
        {"1012", 2, 5, 3},    {"z!", 36, 35, 1},   {"0x100000000", 0, 0, 11},
        {"123", 10, 123, 3},  {"", 0, 0, 0},       {"0x", 0, 0, 1},
        {"+12", 0, 0, 0},     {" 12", 0, 0, 0},    {"12", 1, 0, 0},
        {"12", 37, 0, 0}};
    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        char *end;
        assert(os_strtoul(cases[index].text, &end, cases[index].base) ==
               cases[index].value);
        assert(end == cases[index].text + cases[index].consumed);
    }
    assert(os_strtoul("42", NULL, 10) == 42);
    os_flush_cpu_write_combine_buffer();
    assert(barriers == 1);
}

static void process_identity(void) {
    thread_error = false;
    assert(os_get_current_process() == 321);
    void *pid = os_get_pid_info();
    NvU32 identifier;
    assert(pid != NULL && allocations == 1);
    process_id = 654;
    assert(os_find_ns_pid(pid, &identifier) == NV_OK && identifier == 321);
    assert(os_find_ns_pid(NULL, &identifier) == NV_ERR_INVALID_ARGUMENT);
    assert(os_find_ns_pid(pid, NULL) == NV_ERR_INVALID_ARGUMENT);
    NvU32 absent = 0;
    assert(os_find_ns_pid(&absent, &identifier) == NV_ERR_OBJECT_NOT_FOUND);
    os_put_pid_info(pid);
    os_put_pid_info(NULL);
    assert(allocations == 0);
    fail_allocation = true;
    assert(os_get_pid_info() == NULL);
    fail_allocation = false;
    process_id = UINT32_MAX;
    assert(os_get_current_process() == UINT32_MAX);
    const uint64_t invalid[] = {0, (uint64_t)UINT32_MAX + 1U};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        process_id = invalid[i];
        if (setjmp(panic) == 0) {
            (void)os_get_current_process();
            assert(false);
        }
    }
    process_id = 321;
    missing_bootstrap = true;
    if (setjmp(panic) == 0) {
        (void)os_get_current_process();
        assert(false);
    }
    missing_bootstrap = false;
    char name[8] = {0};
    os_get_current_process_name(name, sizeof(name));
    assert(!strcmp(name, "nvidia-"));
    const char *arguments[] = {"display.elf"};
    bootstrap.argument_count = 1;
    bootstrap.argv = (uintptr_t)arguments;
    os_get_current_process_name(name, sizeof(name));
    assert(!strcmp(name, "display"));
    os_get_current_process_name(name, 1);
    assert(name[0] == 0);
    name[0] = 'x';
    os_get_current_process_name(name, 0);
    assert(name[0] == 'x');
    os_get_current_process_name(NULL, sizeof(name));
}

static void absent_cgroups(void) {
    assert(os_cgroup_implementation() == OS_CGROUP_IMPL_NONE);
    assert(os_cgroup_for_pid(321, NULL, 0) == NULL);
    assert(os_cgroup_get_from_fd(0) == NULL && os_cgroup_parent(NULL) == NULL);
    void *pool = (void *)1, *limit = (void *)1;
    assert(os_dmem_cgroup_register_region("GPU", 4096, 0, &pool) == NULL);
    assert(pool == NULL);
    pool = (void *)1;
    assert(os_dmem_cgroup_try_charge(NULL, 4096, &pool, &limit) ==
           NV_ERR_NOT_SUPPORTED);
    assert(pool == NULL && limit == NULL);
    limit = (void *)1;
    assert(os_dmem_cgroup_try_charge(NULL, 4096, NULL, &limit) ==
           NV_ERR_INVALID_ARGUMENT);
    assert(limit == NULL);
    NvBool hit_low = NV_TRUE;
    assert(!os_dmem_cgroup_state_evict_valuable(NULL, NULL, NV_TRUE, &hit_low));
    assert(!hit_low);
    assert(!os_dmem_cgroup_state_evict_valuable(NULL, NULL, NV_FALSE, NULL));
    os_dmem_cgroup_unregister_region(NULL, NULL, 0);
    os_dmem_cgroup_uncharge(NULL, 0);
    os_dmem_cgroup_pool_state_put(NULL);
    os_cgroup_get(NULL);
    os_cgroup_put(NULL);
}

static void ports(void) {
    os_io_write_dword(0x3d4, 0xfedcba98);
    assert(port_number == 0x3d4 && port_value == 0xfedcba98);
    assert(os_io_read_dword(0x3d5) == 0xfedcba98 && port_number == 0x3d5);
    os_io_write_word(0xffff, 0xabcd);
    assert(port_number == 0xffff && port_value == 0xabcd);
    assert(os_io_read_word(0x3d5) == 0xabcd && port_number == 0x3d5);
    os_io_write_byte(0, 0xef);
    assert(port_number == 0 && port_value == 0xef);
    assert(os_io_read_byte(0x3d5) == 0xef && port_number == 0x3d5);
    unsigned int before = port_calls;
    assert(os_io_read_byte(0x10000) == UINT8_MAX);
    assert(os_io_read_word(0x10000) == UINT16_MAX);
    assert(os_io_read_dword(UINT32_MAX) == UINT32_MAX);
    os_io_write_byte(0x10000, 0);
    os_io_write_word(0x10000, 0);
    os_io_write_dword(UINT32_MAX, 0);
    ports_available = false;
    assert(os_io_read_byte(0) == UINT8_MAX);
    assert(os_io_read_word(0) == UINT16_MAX);
    assert(os_io_read_dword(0) == UINT32_MAX);
    os_io_write_byte(0, 0);
    os_io_write_word(0, 0);
    os_io_write_dword(0, 0);
    assert(port_calls == before);
    ports_available = true;
}

int main(void) {
    assert(os_page_size == AETHER_PAGE_SIZE &&
           os_max_page_size == os_page_size);
    assert((UINT64_C(1) << os_page_shift) == os_page_size);
    assert(os_page_mask == ~(os_page_size - 1U));
    assert(!os_cc_enabled && !os_cc_sev_snp_enabled && !os_cc_sme_enabled);
    assert(!os_cc_snp_vtom_enabled && !os_cc_tdx_enabled &&
           !os_dma_buf_enabled);
    assert(!os_is_isr() && os_semaphore_may_sleep());
    assert(!os_is_vgx_hyper() && !os_is_grid_supported());
    assert(!os_supports_kernel_suspend_notifiers() &&
           !os_get_grid_csp_support());
    assert(os_device_vm_present() == NV_ERR_NOT_SUPPORTED);
    assert(os_is_administrator() && os_is_init_ns());
    assert(!os_check_access(RS_ACCESS_PERFMON) &&
           !os_check_access(RS_ACCESS_NICE));
    NvU32 uid = UINT32_MAX;
    assert(os_get_euid(&uid) == NV_OK && uid == 0);
    assert(os_get_euid(NULL) == NV_ERR_INVALID_ARGUMENT);
    assert(os_get_current_process_flags() == OS_CURRENT_PROCESS_FLAG_NONE);
    assert(!os_imex_channel_is_supported &&
           os_get_reclaimable_memory_usage() == 0);
    assert(os_get_monotonic_tick_resolution_ns() > 0);
    os_version_info version;
    assert(os_get_version_info(&version) == NV_OK);
    assert(version.os_build_number == AETHER_INFO_ABI_VERSION);
    assert(!strcmp(version.os_build_version_str, "Aether"));
    assert(strlen(version.os_build_date_plus_str) != 0);
    assert(os_get_version_info(NULL) == NV_ERR_INVALID_ARGUMENT);
    clocks();
    random_bytes();
    strings();
    process_identity();
    absent_cgroups();
    ports();
    puts("nvidia: deadlines, native thread identity, entropy reads and string "
         "services passed");
    return 0;
}
