#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <unistd.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/syscall.h>
#include <lcompat/firmware.h>
#include <lcompat/net.h>
#include <lcompat/usb.h>
#include <lcompat/wireless.h>
#include <lkl_host.h>

static volatile sig_atomic_t stopping;
static void stop(int signal_number) {
    (void)signal_number;
    stopping = 1;
}

static int run(aether_handle_t bus, const char *path) {
    char *attribute = NULL;
    if (asprintf(&attribute, "%s/aether_endpoint", path) < 0)
        return -ENOMEM;
    FILE *f = fopen(attribute, "r");
    int result = f ? 0 : -errno;
    free(attribute);
    if (!f)
        return result == -ENOENT ? 0 : result;
    char *name = NULL;
    size_t capacity = 0;
    ssize_t n = getline(&name, &capacity, f);
    fclose(f);
    if (n <= 0) {
        free(name);
        return -EINVAL;
    }
    name[strcspn(name, "\n")] = 0;
    int64_t endpoint = ambus_resolve(bus, name, UINT64_C(1000000000));
    free(name);
    if (endpoint < 0)
        return access(path, F_OK) < 0 && errno == ENOENT ? 0 : -EAGAIN;
    bool running = false;
    struct lcompat_usb *usb = NULL;
    struct lcompat_net *net = NULL;
    result = lkl_init(&lkl_host_ops);
    if (result)
        goto close;
    result = lkl_start_kernel("loglevel=7");
    if (result)
        goto cleanup;
    running = true;
    result = lcompat_stage_firmware("/usr/lib/firmware",
                                    "/usr/lib/lcompat/rtw88/firmware.list");
    if (!result)
        result = lcompat_wireless_reload_regdb();
    if (result)
        goto cleanup;
    result = (int)lkl_sys_mkdir("/sys", 0755);
    if (result == 0 || result == -LKL_EEXIST)
        result = (int)lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
    if (result == 0)
        result = lcompat_usb_attach((aether_handle_t)endpoint, &usb);
    if (result == 0)
        result = lcompat_net_start(true, &net);
    if (result < 0)
        goto cleanup;
    while (!stopping) {
        result = lcompat_usb_poll(usb);
        /* Removal revokes the bus session. A private kernel can still have
         * workers blocked on this device. Process exit releases their IPC
         * channels and mappings without waiting for another USB completion. */
        if (result == -ENODEV)
            _Exit(EXIT_SUCCESS);
        if (result < 0)
            break;
        if (!result) {
            uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
            (void)aether_wait_queues(NULL, 0, now + UINT64_C(1000000));
        }
    }
cleanup:
    lcompat_usb_detach(usb);
    lcompat_net_stop(net);
    if (running) {
        int halted = (int)lkl_sys_halt();
        if (result >= 0)
            result = halted;
    }
    lkl_cleanup();
close:
    (void)aether_destroy_handle((aether_handle_t)endpoint);
    return result == -ENODEV || result >= 0 ? 0 : result;
}

int main(int argc, char **argv) {
    const struct aether_bootstrap *boot =
        (const void *)getauxval(AETHER_AT_BOOTSTRAP);
    if (argc != 2 || !boot || !boot->endpoint)
        return EXIT_FAILURE;
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL))
        return EXIT_FAILURE;
    int result = run(boot->endpoint, argv[1]);
    if (result)
        fprintf(stderr, "%s: %s: %s\n", argv[0], argv[1], strerror(-result));
    return result ? EXIT_FAILURE : EXIT_SUCCESS;
}
