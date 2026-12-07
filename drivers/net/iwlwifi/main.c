#include <errno.h>
#include <aether/syscall.h>
#include <lcompat/device-aliases.h>
#include <lcompat/host-firmware.h>
#include <lcompat/host-thread.h>
#include <lcompat/native.h>
#include <lcompat/net.h>
#include <lcompat/pci-host.h>
#include <lkl_host.h>

static int remove_device(const char *path) {
    int fd = (int)lkl_sys_open(path, LKL_O_WRONLY, 0);
    if (fd < 0)
        return fd == -ENOENT ? 0 : fd;
    long written = lkl_sys_write(fd, "1", 1);
    lkl_sys_close(fd);
    return written == 1 ? 0 : written < 0 ? (int)written : -EIO;
}

static int serve(aether_handle_t management, const char *binding) {
    struct lcompat_net *net;
    int result = (int)lkl_sys_access(binding, 0);
    if (result < 0)
        return result == -ENOENT ? -ENODEV : result;
    result = lcompat_net_start(management, true, &net);
    if (result)
        return result;
    do {
        lcompat_delay(UINT64_C(1000000000));
        /* Firmware loading is asynchronous and can detach the driver. */
        result = (int)lkl_sys_access(binding, 0);
    } while (!result);
    lcompat_net_stop(net);
    return result == -ENOENT ? -ENODEV : result;
}

static int run(const struct aether_bootstrap *boot, const char *slot) {
    aether_lkl_thread_init(boot);
    struct lkl_host_operations ops = lkl_host_ops;
    struct lcompat_pci *pci;
    int result = lcompat_pci_host_open(boot->devices, slot, &ops, &pci);
    if (result)
        return result;
    /* Legacy interrupts are polled. Shorten the wait for RX and TX completions.
     */
    lcompat_pci_host_set_irq_interval(pci, 250);

    struct aether_kernel_info system;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &system, sizeof(system)) !=
        sizeof(system)) {
        result = -EIO;
        goto close;
    }
    /* Reserve a share of available RAM for the private kernel and its rings. */
    uint64_t pages = system.available_pages / 16;
    if (!pages || !system.page_size || pages > SIZE_MAX / system.page_size) {
        result = -ENOMEM;
        goto close;
    }
    size_t bytes = pages * system.page_size;
    result = lcompat_pci_host_reserve_ram(pci, bytes);
    if (result)
        goto close;

    const struct aether_device_info *id = lcompat_pci_identity(pci);
    /* LKL mirrors the bus and function in its sole PCI domain (0000). */
    char binding[sizeof("/sys/bus/pci/drivers/iwlwifi/0000:ff:ff.f")];
    char remove[sizeof("/sys/bus/pci/devices/0000:ff:ff.f/remove")];
    usnprintf(binding, sizeof(binding),
              "/sys/bus/pci/drivers/iwlwifi/0000:%02x:%02x.%x", id->pci_bus,
              id->pci_slot, id->pci_function);
    usnprintf(remove, sizeof(remove),
              "/sys/bus/pci/devices/0000:%02x:%02x.%x/remove", id->pci_bus,
              id->pci_slot, id->pci_function);
    result = lcompat_firmware_host(boot, &ops);
    if (result)
        goto close;
    result = lkl_init(&ops);
    if (result)
        goto close;
    result = lkl_start_kernel("mem=%zu lkl_pci=%s iwlwifi.remove_when_gone=1",
                              bytes, slot);
    if (!result) {
        result = (int)lkl_sys_mkdir("/sys", 0755);
        if (!result || result == -EEXIST)
            result = (int)lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
        if (!result) {
            result = serve(boot->management, binding);
            int removed = remove_device(remove);
            if (!result)
                result = removed;
        }
        int halted = (int)lkl_sys_halt();
        if (!result)
            result = halted;
    }
    lkl_cleanup();
close:
    lcompat_firmware_host_close();
    lcompat_pci_host_close(pci);
    return result;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (!boot->management || !boot->devices)
        return -EINVAL;
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    if (boot->argument_count == 1)
        return lcompat_pci_discover(boot, argv[0], device_aliases);
    if (boot->argument_count != 2)
        return -EINVAL;
    int result = run(boot, argv[1]);
    if (result)
        lcompat_log("iwlwifi: %s: driver stopped (%d)", argv[1], result);
    return result;
}
