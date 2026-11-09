#include "server.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <nvidia-modeset-os-interface.h>
#include <os-interface.h>

void *nvkms_alloc(size_t size, NvBool zero) {
    return zero ? ucalloc(1, size) : umalloc(size);
}

void nvkms_free(void *pointer, size_t size) {
    (void)size;
    ufree(pointer);
}

void *nvkms_memset(void *pointer, NvU8 value, size_t size) {
    return memset(pointer, value, size);
}

void *nvkms_memcpy(void *destination, const void *source, size_t size) {
    return memcpy(destination, source, size);
}

void *nvkms_memmove(void *destination, const void *source, size_t size) {
    return memmove(destination, source, size);
}

int nvkms_memcmp(const void *left, const void *right, size_t size) {
    return memcmp(left, right, size);
}

size_t nvkms_strlen(const char *text) { return strlen(text); }

int nvkms_strcmp(const char *left, const char *right) {
    return os_string_compare(left, right);
}

NvU64 nvkms_get_usec(void) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0) {
        static const char message[] = "nvidia-open: modeset clock failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    return (uint64_t)now / 1000U;
}

void nvkms_usleep(NvU64 microseconds) {
    while (microseconds != 0) {
        NvU32 count =
            microseconds > UINT32_MAX ? UINT32_MAX : (NvU32)microseconds;
        if (os_delay_us(count) != NV_OK) {
            static const char message[] = "nvidia-open: modeset delay failed";
            aether_log_panic(message, sizeof(message) - 1U);
        }
        microseconds -= count;
    }
}

void nvkms_yield(void) { (void)os_schedule(); }

nvkms_sema_handle_t *nvkms_sema_alloc(void) { return os_alloc_semaphore(1); }

void nvkms_sema_free(nvkms_sema_handle_t *semaphore) {
    os_free_semaphore(semaphore);
}

void nvkms_sema_down(nvkms_sema_handle_t *semaphore) {
    if (os_acquire_semaphore(semaphore) != NV_OK) {
        static const char message[] =
            "nvidia-open: modeset semaphore wait failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
}

void nvkms_sema_up(nvkms_sema_handle_t *semaphore) {
    if (os_release_semaphore(semaphore) != NV_OK) {
        static const char message[] =
            "nvidia-open: modeset semaphore release failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
}

NvBool nvkms_output_rounding_fix(void) { return NV_TRUE; }
NvBool nvkms_hdmi_deepcolor(void) { return NV_TRUE; }
NvBool nvkms_opportunistic_display_sync(void) { return NV_TRUE; }
NvBool nvkms_enable_overlay_layers(void) { return NV_TRUE; }
NvBool nvkms_conceal_vrr_caps(void) { return NV_FALSE; }
NvBool nvkms_enhanced_pcon_support(void) { return NV_FALSE; }
NvBool nvkms_disable_hdmi_frl(void) { return NV_FALSE; }
NvBool nvkms_disable_vrr_memclk_switch(void) { return NV_FALSE; }
NvBool nvkms_debug_logging(void) { return NV_FALSE; }
NvU32 nvkms_max_output_color_bpc(void) { return 10; }

enum NvKmsFrlRateForce nvkms_force_frl_rate(void) {
    return NVKMS_FRL_RATE_FORCE_NONE;
}

enum NvKmsDebugForceColorSpace nvkms_debug_force_color_space(void) {
    return NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE;
}

NvBool nvkms_test_fail_alloc_core_channel(
    enum NvKmsFailAllocCoreChannelMethod method) {
    (void)method;
    return NV_FALSE;
}

/* NVKMS keeps its own mappings uncached, and there are no syncpoints. */
NvBool nvkms_allow_write_combining(void) { return NV_FALSE; }
NvBool nvkms_kernel_supports_syncpts(void) { return NV_FALSE; }

NvBool nvkms_syncpt_op(enum NvKmsSyncPtOp operation,
                       NvKmsSyncPtOpParams *parameters) {
    (void)operation;
    (void)parameters;
    return NV_FALSE;
}

/* Native clients use handles; there are no NVKMS or RM file descriptors. */
void *nvkms_get_per_open_data(int descriptor) {
    (void)descriptor;
    return NULL;
}

/* An RM-exported surface arrives on an nvidiactl fd, not as a dma-buf. */
NvBool nvkms_fd_is_nvidia_chardev(int descriptor) {
    return nvidia_fd_is_chardev(descriptor) ? NV_TRUE : NV_FALSE;
}

struct nvkms_backlight_device *nvkms_register_backlight(NvU32 gpu_id,
                                                        NvU32 display_id,
                                                        void *private,
                                                        NvU32 brightness) {
    (void)gpu_id;
    (void)display_id;
    (void)private;
    (void)brightness;
    return NULL;
}

void nvkms_unregister_backlight(struct nvkms_backlight_device *device) {
    (void)device;
}

void nvkms_extcon_report_hdmi(NvBool connected) { (void)connected; }
void nvkms_extcon_report_hdmi_audio(NvBool connected) { (void)connected; }
