#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/kms-os.c"

static bool fail_allocate, fail_clock, fail_delay, fail_semaphore, jumped;
static size_t allocations;
static uint64_t slept;
static unsigned int delays, yields;
static jmp_buf panic;

void *umalloc(size_t size) {
    if (fail_allocate)
        return NULL;
    void *result = malloc(size);
    assert(result != NULL);
    ++allocations;
    return result;
}

void *ucalloc(size_t count, size_t size) {
    assert(count == 1);
    void *result = umalloc(size);
    if (result != NULL)
        memset(result, 0, size);
    return result;
}

void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}

int64_t aether_clock(enum aether_clock clock) {
    assert(clock == AETHER_CLOCK_MONOTONIC);
    return fail_clock ? AETHER_NOT_SUPPORTED : INT64_C(1234567890);
}

NV_STATUS os_delay_us(NvU32 microseconds) {
    slept += microseconds;
    ++delays;
    return fail_delay ? NV_ERR_OPERATING_SYSTEM : NV_OK;
}

NV_STATUS os_schedule(void) {
    ++yields;
    return NV_OK;
}

NvS32 os_string_compare(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return (unsigned char)*left - (unsigned char)*right;
}

void *os_alloc_semaphore(NvU32 count) {
    NvU32 *value = umalloc(sizeof(*value));
    if (value != NULL)
        *value = count;
    return value;
}

void os_free_semaphore(void *pointer) { ufree(pointer); }

NV_STATUS os_acquire_semaphore(void *pointer) {
    if (fail_semaphore)
        return NV_ERR_OPERATING_SYSTEM;
    NvU32 *value = pointer;
    assert(*value != 0);
    --*value;
    return NV_OK;
}

NV_STATUS os_release_semaphore(void *pointer) {
    if (fail_semaphore)
        return NV_ERR_OPERATING_SYSTEM;
    ++*(NvU32 *)pointer;
    return NV_OK;
}

_Noreturn void aether_log_panic(const char *message, size_t size) {
    assert(size != 0 && strstr(message, "failed") != NULL);
    jumped = true;
    longjmp(panic, 1);
}

int main(void) {
    assert(nvkms_output_rounding_fix() && nvkms_hdmi_deepcolor() &&
           nvkms_opportunistic_display_sync() && nvkms_enable_overlay_layers());
    assert(!nvkms_conceal_vrr_caps() && !nvkms_enhanced_pcon_support() &&
           !nvkms_disable_hdmi_frl() && !nvkms_disable_vrr_memclk_switch() &&
           !nvkms_debug_logging());
    assert(nvkms_max_output_color_bpc() == 10);
    assert(nvkms_force_frl_rate() == NVKMS_FRL_RATE_FORCE_NONE);
    assert(nvkms_debug_force_color_space() ==
           NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE);
    assert(!nvkms_test_fail_alloc_core_channel(
        NVKMS_FAIL_ALLOC_CORE_CHANNEL_RM_SETUP_CORE_CHANNEL));
    assert(!nvkms_allow_write_combining() && !nvkms_kernel_supports_syncpts());
    NvKmsSyncPtOpParams syncpoint = {.alloc.id = 42};
    assert(!nvkms_syncpt_op(NVKMS_SYNCPT_OP_ALLOC, &syncpoint));
    assert(syncpoint.alloc.id == 42);
    assert(nvkms_get_per_open_data(-1) == NULL);
    assert(!nvkms_fd_is_nvidia_chardev(0));
    assert(nvkms_register_backlight(1, 2, NULL, 50) == NULL);
    nvkms_unregister_backlight(NULL);
    nvkms_extcon_report_hdmi(NV_TRUE);
    nvkms_extcon_report_hdmi_audio(NV_FALSE);
    unsigned char *memory = nvkms_alloc(31, NV_TRUE);
    assert(memory != NULL);
    for (size_t i = 0; i < 31; ++i)
        assert(memory[i] == 0);
    assert(nvkms_memset(memory, 0x87, 31) == memory);
    for (size_t i = 0; i < 31; ++i)
        assert(memory[i] == 0x87);
    nvkms_free(memory, 31);
    nvkms_sema_handle_t *semaphore = nvkms_sema_alloc();
    assert(semaphore != NULL);
    nvkms_sema_down(semaphore);
    nvkms_sema_up(semaphore);
    nvkms_sema_up(semaphore);
    nvkms_sema_down(semaphore);
    nvkms_sema_down(semaphore);
    fail_semaphore = true;
    if (setjmp(panic) == 0)
        nvkms_sema_down(semaphore);
    assert(jumped);
    jumped = false;
    if (setjmp(panic) == 0)
        nvkms_sema_up(semaphore);
    assert(jumped);
    jumped = fail_semaphore = false;
    nvkms_sema_free(semaphore);
    assert(allocations == 0);
    fail_allocate = true;
    assert(nvkms_alloc(31, NV_TRUE) == NULL);
    assert(nvkms_alloc(31, NV_FALSE) == NULL);
    assert(nvkms_sema_alloc() == NULL);
    nvkms_free(NULL, 0);
    fail_allocate = false;

    unsigned char original[64], expected[64], actual[64];
    for (size_t i = 0; i < sizeof(original); ++i)
        original[i] = (unsigned char)i;
    for (size_t size = 0; size <= sizeof(original); ++size) {
        for (size_t source = 0; source + size <= sizeof(original); ++source) {
            for (size_t destination = 0; destination + size <= sizeof(original);
                 ++destination) {
                for (size_t i = 0; i < sizeof(original); ++i)
                    expected[i] = actual[i] = original[i];
                for (size_t i = 0; i < size; ++i)
                    expected[destination + i] = original[source + i];
                assert(nvkms_memmove(actual + destination, actual + source,
                                     size) == actual + destination);
                assert(nvkms_memcmp(actual, expected, sizeof(actual)) == 0);
            }
        }
    }
    assert(nvkms_memcpy(actual, original, sizeof(actual)) == actual);
    assert(nvkms_memcmp(actual, original, sizeof(actual)) == 0);
    assert(nvkms_strlen("test") == 4 && nvkms_strcmp("a", "b") < 0);
    assert(nvkms_get_usec() == 1234567);
    nvkms_usleep(0);
    assert(delays == 0);
    nvkms_usleep((NvU64)UINT32_MAX + 123U);
    assert(delays == 2 && slept == (uint64_t)UINT32_MAX + 123U);
    nvkms_yield();
    assert(yields == 1);
    fail_clock = true;
    if (setjmp(panic) == 0)
        (void)nvkms_get_usec();
    assert(jumped);
    fail_clock = jumped = false;
    fail_delay = true;
    if (setjmp(panic) == 0)
        nvkms_usleep(1);
    assert(jumped && allocations == 0);
    puts("NVIDIA KMS platform memory, synchronization and time passed");
    return 0;
}
