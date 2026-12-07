#include <errno.h>
#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/usb-service.h>
#include <lcompat/device-aliases.h>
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

static int match(aether_handle_t endpoint) {
    uint32_t count = 1;
    for (uint32_t i = 0; i < count; ++i) {
        struct usb_match_info id;
        int result = usb_client_describe(endpoint, i, &id, &count);
        if (result != AETHER_OK)
            return result;
        char alias[80];
        usnprintf(
            alias, sizeof(alias),
            "usb:v%04Xp%04Xd%04Xdc%02Xdsc%02Xdp%02Xic%02Xisc%02Xip%02Xin%02X",
            id.vendor, id.product, id.revision, id.device_class,
            id.device_subclass, id.device_protocol, id.interface_class,
            id.interface_subclass, id.interface_protocol, id.number);
        if (lcompat_matches(alias, device_aliases))
            return AETHER_OK;
    }
    return AETHER_NOT_SUPPORTED;
}

struct device {
    struct device *next;
    char name[AMBUS_NAME_SIZE];
    aether_handle_t driver;
    bool seen, ignored;
};

static void consider(const struct aether_bootstrap *boot, const char *path,
                     struct aether_archive *archive, struct device **devices,
                     const char name[AMBUS_NAME_SIZE],
                     aether_handle_t endpoint) {
    struct device *device = *devices;
    while (device && memcmp(device->name, name, AMBUS_NAME_SIZE))
        device = device->next;
    if (!device) {
        device = ucalloc(1, sizeof(*device));
        if (!device)
            return;
        memcpy(device->name, name, AMBUS_NAME_SIZE);
        device->next = *devices;
        *devices = device;
    }
    device->seen = true;
    if (device->driver) {
        struct aether_program_info info;
        if (!aether_program_info(device->driver, &info) &&
            info.state != AETHER_PROGRAM_DEAD)
            return;
        (void)aether_destroy_handle(device->driver);
        device->driver = 0;
    }
    if (device->ignored)
        return;
    int result = match(endpoint);
    if (result != AETHER_OK) {
        device->ignored = result == AETHER_NOT_SUPPORTED;
        return;
    }
    if (!archive->data) {
        result = lcompat_archive_open(boot, archive);
        if (result)
            goto failed;
    }
    result = lcompat_spawn(boot, archive, path, name, &device->driver);
failed:
    if (result)
        lcompat_log("rtw88: driver for %s did not start (%d)", name, result);
}

static int discover(const struct aether_bootstrap *boot, const char *path) {
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return lcompat_errno(queue);
    int64_t mapped = aether_queue_map(queue, 0, 0);
    if (mapped < 0)
        return lcompat_errno(mapped);
    const struct aether_queue_header *header = (void *)(uintptr_t)mapped;
    int64_t reply = aether_channel_create(queue);
    if (reply < 0)
        return lcompat_errno(reply);
    struct aether_archive archive = {0};
    struct device *devices = NULL;
    uint64_t cookie = 0;
    for (;;) {
        char cursor[AMBUS_NAME_SIZE] = {0};
        for (;;) {
            int result = ambus_enumerate(boot->endpoint, reply, "usb/device/",
                                         cursor, ++cookie);
            if (result)
                break;
            uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                UINT64_C(1000000000);
            struct aether_completion completion;
            aether_handle_t endpoint = 0;
            struct ambus_control control;
            for (;;) {
                struct aether_queue_wait wait = {queue,
                                                 aether_queue_sequence(header)};
                result =
                    aether_queue_receive(queue, header, &completion, &endpoint);
                if (result == AETHER_OK) {
                    if (completion.cookie == cookie &&
                        ambus_decode(&completion, &control) == AETHER_OK)
                        break;
                    if (endpoint)
                        (void)aether_destroy_handle(endpoint);
                    continue;
                }
                if (result != AETHER_BUSY)
                    break;
                result = aether_wait_queues(&wait, 1, deadline);
                if (result != AETHER_OK && result != AETHER_INTERRUPTED)
                    break;
            }
            if (result)
                break;
            if (endpoint && control.status == AETHER_OK &&
                completion.flags == AETHER_COMPLETION_CHANNEL) {
                consider(boot, path, &archive, &devices, control.name,
                         endpoint);
                memcpy(cursor, control.name, sizeof(cursor));
            }
            if (endpoint)
                (void)aether_destroy_handle(endpoint);
            if (control.status == AETHER_NOT_FOUND) {
                for (struct device **at = &devices; *at;) {
                    struct device *device = *at;
                    if (device->seen) {
                        device->seen = false;
                        at = &device->next;
                    } else {
                        if (device->driver)
                            (void)aether_destroy_handle(device->driver);
                        *at = device->next;
                        ufree(device);
                    }
                }
            }
            if (control.status != AETHER_OK)
                break;
        }
        lcompat_delay(UINT64_C(1000000000));
    }
}

int aether_main(const struct aether_bootstrap *boot) {
    const char *const *argv = (const void *)(uintptr_t)boot->argv;
    if (!boot->management || !boot->endpoint)
        return -EINVAL;
    if (boot->argument_count == 1)
        return discover(boot, argv[0]);
    if (boot->argument_count != 2)
        return -EINVAL;
    int result = run(boot, argv[1]);
    if (result)
        lcompat_log("rtw88: %s: driver stopped (%d)", argv[1], result);
    return result;
}
