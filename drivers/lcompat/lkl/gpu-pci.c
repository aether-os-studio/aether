#include <errno.h>
#include <aether/syscall.h>
#include "native.h"
#include "gpu-pci.h"
#include "host-firmware.h"
#include "host-thread.h"
#include "pci-host.h"
#include "drm.h"
#include <lkl.h>
#include <lkl_host.h>

int lcompat_gpu_run_with_memory(const struct aether_bootstrap *boot,
                                const char *slot, const char *parameters,
                                size_t working_set,
                                lcompat_gpu_publish_fn publish_devices) {
    aether_lkl_thread_init(boot);
    struct lcompat_pci *pci;
    struct lkl_host_operations ops = lkl_host_ops;
    int result = lcompat_pci_host_open(boot->devices, slot, &ops, &pci);
    if (result)
        return result;
    result = lcompat_firmware_host(boot, &ops);
    if (result)
        goto close;
    struct aether_kernel_info system;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &system, sizeof(system)) !=
        sizeof(system)) {
        result = -EIO;
        goto close;
    }
    /* Retain the general Linux page budget alongside the driver's known
     * peak allocations. GPU-local memory stays in its BAR. */
    uint64_t pages = system.available_pages / 16;
    if (!pages || !system.page_size) {
        result = -ENOMEM;
        goto close;
    }
    size_t extra =
        working_set / system.page_size + (working_set % system.page_size != 0);
    if (extra > system.available_pages - pages ||
        pages + extra > SIZE_MAX / system.page_size) {
        lcompat_log("lcompat: %s: insufficient RAM for %zu working-set "
                    "pages and %llu Linux pages (%llu available)\n",
                    slot, extra, (unsigned long long)pages,
                    (unsigned long long)system.available_pages);
        result = -ENOMEM;
        goto close;
    }
    unsigned long bytes = (pages + extra) * system.page_size;
    lcompat_drm_uaccess(&ops);
    result = lkl_init(&ops);
    if (result)
        goto close;
    result = lkl_start_kernel("mem=%lu lkl_pci=%s %s", bytes, slot, parameters);
    if (!result) {
        result = lkl_sys_mkdir("/dev", 0755);
        if (!result || result == -EEXIST)
            result = lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        if (result == -EBUSY)
            result = 0;
        if (!result && publish_devices)
            result =
                publish_devices(boot->endpoint, pci, system.page_size, slot);
        if (!result)
            result = lcompat_drm_serve(boot->endpoint, pci, system.page_size);
        (void)lkl_sys_halt();
    }
    lkl_cleanup();
close:
    lcompat_firmware_host_close();
    lcompat_pci_host_close(pci);
    return result;
}
