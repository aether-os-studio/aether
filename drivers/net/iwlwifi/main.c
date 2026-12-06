#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <aether/syscall.h>
#include <lcompat/host-firmware.h>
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

static int serve(int signal_fd, const char *binding) {
    struct lcompat_net *net;
    int result = (int)lkl_sys_access(binding, F_OK);
    if (result < 0)
        return result == -ENOENT ? -ENODEV : result;
    result = lcompat_net_start(true, &net);
    if (result)
        return result;
    struct pollfd stop = {.fd = signal_fd, .events = POLLIN};
    for (;;) {
        int ready = poll(&stop, 1, 1000);
        if (ready > 0) {
            result = stop.revents & POLLIN ? 0 : -EIO;
            break;
        }
        if (ready < 0 && errno != EINTR) {
            result = -errno;
            break;
        }
        /* Firmware loading is asynchronous and can detach the driver. */
        result = (int)lkl_sys_access(binding, F_OK);
        if (result < 0) {
            if (result == -ENOENT)
                result = -ENODEV;
            break;
        }
    }
    lcompat_net_stop(net);
    return result;
}

static int run(const char *slot, int signal_fd) {
    struct lkl_host_operations ops = lkl_host_ops;
    struct lcompat_pci *pci;
    int result = lcompat_pci_host_open(slot, &ops, &pci);
    if (result)
        return result;
    /* Legacy interrupts are polled. Shorten the wait for RX and TX completions.
     */
    lcompat_pci_host_set_irq_interval(pci, 250);

    char *binding = NULL, *remove = NULL;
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
    if (asprintf(&binding, "/sys/bus/pci/drivers/iwlwifi/0000:%02x:%02x.%x",
                 id->pci_bus, id->pci_slot, id->pci_function) < 0 ||
        asprintf(&remove, "/sys/bus/pci/devices/0000:%02x:%02x.%x/remove",
                 id->pci_bus, id->pci_slot, id->pci_function) < 0) {
        result = -ENOMEM;
        goto close;
    }
    lcompat_firmware_host(&ops);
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
            result = serve(signal_fd, binding);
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
    free(remove);
    free(binding);
    lcompat_pci_host_close(pci);
    return result;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: iwlwifi PCI-device-path\n");
        return EXIT_FAILURE;
    }
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) {
        perror("iwlwifi: sigprocmask");
        return EXIT_FAILURE;
    }
    int fd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (fd < 0) {
        perror("iwlwifi: signalfd");
        return EXIT_FAILURE;
    }
    const char *slot = strrchr(argv[1], '/');
    int result = run(slot ? slot + 1 : argv[1], fd);
    close(fd);
    if (result)
        fprintf(stderr, "iwlwifi: %s: %s\n", argv[1], strerror(-result));
    return result ? EXIT_FAILURE : EXIT_SUCCESS;
}
