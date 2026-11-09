#include "server.h"
#include "kms.h"

#include <aether/boot.h>
#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <nv-chardev-numbers.h>
#include <os-interface.h>

#define DRM_MAJOR 226U

struct nvidia_device **nvidia_gpus;
size_t nvidia_gpu_count;

struct nvidia_device *nvidia_device_of(const nv_state_t *nv) {
    for (size_t index = 0; index < nvidia_gpu_count; ++index)
        if (&nvidia_gpus[index]->nv == nv)
            return nvidia_gpus[index];
    return NULL;
}

static void say(enum aether_log_level level, const char *text) {
    (void)aether_log_print(level, text, strlen(text));
}

static void fail(const char *what, int result) {
    (void)nv_printf(NV_DBG_ERRORS, "nvidia-open: %s failed (%d)\n", what,
                    result);
}

/* Every display-class function of NVIDIA's, by its first BAR. */
static int probe(aether_handle_t authority) {
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &info, sizeof(info));
        if (copied == 0)
            break;
        if (copied != sizeof(info))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        if (info.kind != AETHER_DEVICE_PCI_BAR || info.pci_vendor != 0x10deU ||
            info.pci_bar != 0 || info.resource != AETHER_DEVICE_RESOURCE_MMIO)
            continue;
        if (nvidia_gpu_count >= NV_MINOR_DEVICE_NUMBER_REGULAR_MAX)
            break;
        struct nvidia_device *device = NULL;
        NV_STATUS status = nvidia_rm_open(&device, authority, &info);
        if (status != NV_OK)
            continue;
        struct nvidia_device **grown = urealloc(
            nvidia_gpus, (nvidia_gpu_count + 1U) * sizeof(*nvidia_gpus));
        if (grown == NULL) {
            nvidia_rm_close(device);
            return AETHER_NO_MEMORY;
        }
        nvidia_gpus = grown;
        nvidia_gpus[nvidia_gpu_count++] = device;
    }
    return nvidia_gpu_count != 0 ? AETHER_OK : AETHER_NOT_FOUND;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->devices == 0 ||
        bootstrap->endpoint == 0) {
        say(AETHER_LOG_ERROR, "nvidia-open: started without a device\n");
        return AETHER_INVALID;
    }
    int result = probe(bootstrap->devices);
    if (result == AETHER_NOT_FOUND) {
        say(AETHER_LOG_INFO, "nvidia-open: no supported NVIDIA GPU\n");
        return AETHER_OK;
    }
    if (result != AETHER_OK) {
        fail("probing", result);
        return result;
    }
    struct cdev_server *chardev = NULL, *drm = NULL;
    result =
        cdev_server_start(&chardev, bootstrap->endpoint, NV_MAJOR_DEVICE_NUMBER,
                          &nvidia_chardev_ops, NULL);
    if (result != AETHER_OK) {
        fail("publishing the character devices", result);
        return result;
    }
    /* The card must answer on cdev/226 before posix publishes its node. */
    result = nvidia_drm_init();
    if (result == AETHER_OK)
        result = cdev_server_start(&drm, bootstrap->endpoint, DRM_MAJOR,
                                   &nvidia_drm_ops, NULL);
    if (result == AETHER_OK)
        result = nvidia_display_publish(bootstrap->endpoint);
    if (result != AETHER_OK)
        fail("publishing the DRM card", result);
    say(AETHER_LOG_INFO, "nvidia-open: ready\n");
    /* Everything runs on the servers' threads from here on. */
    static const uint32_t forever = 0;
    for (;;)
        (void)aether_futex_wait(&forever, 0, AETHER_WAIT_FOREVER);
}
