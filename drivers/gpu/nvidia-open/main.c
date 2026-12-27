#include <errno.h>
#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/framebuffer.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <lcompat/device-aliases.h>
#include <lcompat/gpu-pci.h>
#include <lcompat/native.h>
#include <lcompat/nvidia-cdev.h>
#include <lcompat/nvidia-firmware-size.h>
#include <lcompat/pci-host.h>

static aether_handle_t display_bus;
static struct {
    aether_handle_t queue, reply, session;
    const struct aether_queue_header *mapping;
} console;

/* The firmware framebuffer belongs to Aether's display server. Linux fbdev
 * inside this driver has no record of it before RM takes over the GPU. */
bool lkl_nvidia_boot_framebuffer(unsigned long address, unsigned long aperture,
                                 unsigned long *size, unsigned int *width,
                                 unsigned int *height, unsigned int *depth,
                                 unsigned int *pitch) {
    struct aether_framebuffer_info fb;
    if (aether_get_kernel_info(AETHER_INFO_FRAMEBUFFER, 0, &fb, sizeof(fb)) !=
            sizeof(fb) ||
        !aether_framebuffer_valid(&fb) || fb.address != address ||
        fb.size > aperture)
        return false;
    *size = fb.size;
    *width = fb.width;
    *height = fb.height;
    *depth = fb.bits_per_pixel;
    *pitch = fb.stride;
    return true;
}

static int console_reply(uint32_t operation, aether_handle_t *capability) {
    uint64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(1000000000);
    struct aether_completion completion;
    int result;
    do {
        result = aether_queue_wait(console.queue, console.mapping, deadline);
        if (result != AETHER_OK)
            return result;
        result = aether_queue_receive(console.queue, console.mapping,
                                      &completion, capability);
    } while (result == AETHER_BUSY);
    if (result != AETHER_OK)
        return result;
    struct aether_display_control control;
    result = aether_display_decode(&completion, &control);
    if (result != AETHER_OK)
        return result;
    return control.operation == operation ? control.status : AETHER_INVALID;
}

static void console_close(void) {
    if (console.session) {
        const uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
        (void)aether_display_request(console.session, AETHER_DISPLAY_CLOSE, 0,
                                     arguments);
        (void)aether_destroy_handle(console.session);
    }
    if (console.reply) {
        (void)aether_channel_close(console.reply);
        (void)aether_destroy_handle(console.reply);
    }
    if (console.mapping)
        (void)aether_unmap(0, (uintptr_t)console.mapping,
                           console.mapping->mapping_size);
    if (console.queue)
        (void)aether_destroy_handle(console.queue);
    memset(&console, 0, sizeof(console));
}

/* RM serializes these calls with its Linux console lock. Pause Aether's
 * console too while RM changes the GPU's BAR1 page tables. */
void lkl_nvidia_boot_console_access(bool enable) {
    if (enable) {
        console_close();
        return;
    }
    int64_t endpoint =
        ambus_resolve(display_bus, "display/simple", UINT64_C(250000000));
    if (endpoint < 0)
        return;
    int64_t result = aether_queue_create(4);
    if (result < 0)
        goto out;
    console.queue = result;
    result = aether_queue_map(console.queue, 0, 0);
    if (result < 0)
        goto out;
    console.mapping = (const void *)(uintptr_t)result;
    result = aether_channel_create(console.queue);
    if (result < 0)
        goto out;
    console.reply = result;
    result = aether_display_connect(endpoint, console.reply,
                                    AETHER_DISPLAY_CONSOLE, 0);
    if (result == AETHER_OK)
        result = console_reply(AETHER_DISPLAY_CONNECT, &console.session);
    if (result != AETHER_OK || !console.session)
        goto out;

    const uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    result = aether_display_request(console.session, AETHER_DISPLAY_BOOT_ACCESS,
                                    0, arguments);
    if (result == AETHER_OK) {
        aether_handle_t capability = 0;
        result = console_reply(AETHER_DISPLAY_BOOT_ACCESS, &capability);
        if (capability)
            (void)aether_destroy_handle(capability);
    }
out:
    (void)aether_destroy_handle(endpoint);
    if (result != AETHER_OK || !console.session)
        console_close();
}

int aether_main(const struct aether_bootstrap *boot) {
    if (!boot->endpoint || !boot->devices)
        return -EINVAL;
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    if (boot->argument_count == 1)
        return lcompat_pci_discover(boot, argv[0], device_aliases);
    if (boot->argument_count != 2)
        return -EINVAL;

    display_bus = boot->endpoint;
    lcompat_log("nvidia-open: probing PCI %s", argv[1]);
    int result = lcompat_gpu_run_with_memory(
        boot, argv[1], "nvidia_drm.modeset=1 nvidia.NVreg_EnableMSI=0",
        NVIDIA_FIRMWARE_WORKING_SET, lcompat_nvidia_publish);
    if (result)
        lcompat_log("nvidia-open: %s: initialization failed (%d)", argv[1],
                    result);
    return result;
}
