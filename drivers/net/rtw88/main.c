#include <errno.h>
#include <aether/ambus.h>
#include <aether/syscall.h>
#include <lcompat/firmware.h>
#include <lcompat/host-thread.h>
#include <lcompat/native.h>
#include <lcompat/net.h>
#include <lcompat/usb.h>
#include <lcompat/wireless.h>
#include <lkl_host.h>

static int run(const struct aether_bootstrap *boot, const char *name) {
    aether_lkl_thread_init(boot);
    int64_t endpoint =
        ambus_resolve(boot->endpoint, name, UINT64_C(1000000000));
    if (endpoint < 0)
        return lcompat_errno(endpoint);
    bool running = false;
    struct lcompat_usb *usb = NULL;
    struct lcompat_net *net = NULL;
    int result = lkl_init(&lkl_host_ops);
    if (result)
        goto close;
    result = lkl_start_kernel("loglevel=7");
    if (result)
        goto cleanup;
    running = true;
    result =
        lcompat_stage_firmware(boot, "usr/lib/lcompat/rtw88/firmware.list");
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
        result = lcompat_net_start(boot->management, true, &net);
    if (result < 0)
        goto cleanup;
    for (;;) {
        result = lcompat_usb_poll(usb);
        /* Unplug may leave private Linux workers waiting on a transfer.
         * Release the whole process when the bus revokes the session. */
        if (result == -ENODEV)
            aether_program_exit(0);
        if (result < 0)
            break;
        if (!result)
            lcompat_delay(UINT64_C(1000000));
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

int aether_main(const struct aether_bootstrap *boot) {
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    if (!boot->management || !boot->endpoint)
        return -EINVAL;
    if (boot->argument_count != 2)
        return -EINVAL;
    int result = run(boot, argv[1]);
    if (result)
        lcompat_log("rtw88: %s: driver stopped (%d)", argv[1], result);
    return result;
}
