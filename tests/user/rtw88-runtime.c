#include <aether/string.h>
#include <lcompat/firmware.h>
#include <lcompat/host-thread.h>
#include <lcompat/native.h>
#include <lcompat/wireless.h>
#include <lkl_host.h>

static int compare_image(const struct aether_archive *archive,
                         const char *path) {
    struct aether_archive_entry image;
    if (aether_archive_find(archive, path + 1, &image))
        return 1;
    int fd = (int)lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0)
        return 1;
    char data[4096];
    size_t read = 0;
    int result = 0;
    while (read < image.size) {
        size_t remaining = image.size - read;
        size_t chunk = remaining < sizeof(data) ? remaining : sizeof(data);
        long size = lkl_sys_read((unsigned int)fd, data, chunk);
        if (size != (long)chunk || memcmp(data, image.data + read, chunk)) {
            result = 1;
            break;
        }
        read += chunk;
    }
    if (!result && lkl_sys_read((unsigned int)fd, data, 1) != 0)
        result = 1;
    lkl_sys_close((unsigned int)fd);
    return result;
}

static int check_firmware(const struct aether_bootstrap *boot) {
    const char *manifest = "usr/lib/lcompat/rtw88/firmware.list";
    if (lcompat_stage_firmware(boot, manifest))
        return 1;
    struct aether_archive archive = {0};
    if (lcompat_archive_open(boot, &archive))
        return 1;
    struct aether_archive_entry list;
    int result = aether_archive_find(&archive, manifest, &list) != 0;
    for (size_t start = 0; !result && start < list.size;) {
        size_t next = start;
        while (next < list.size && list.data[next] != '\n')
            ++next;
        char path[256];
        int length = usnprintf(path, sizeof(path), "/lib/firmware/%.*s",
                               (int)(next - start), list.data + start);
        result = length < 0 || (size_t)length >= sizeof(path) ||
                 compare_image(&archive, path);
        start = next + 1;
    }
    lcompat_archive_close(&archive);
    return result;
}

int aether_main(const struct aether_bootstrap *boot) {
    aether_lkl_thread_init(boot);
    lkl_ulong_t stack_size;
    uintptr_t stack = (uintptr_t)aether_lkl_thread_stack(&stack_size);
    uintptr_t local = (uintptr_t)&stack_size;
    if (!stack || local < stack || local - stack >= stack_size)
        return 1;
    if (lkl_init(&lkl_host_ops) || lkl_start_kernel("mem=96M"))
        return 1;
    int failed = check_firmware(boot) || lcompat_wireless_reload_regdb() != 0;
    /* Check propagation of a cfg80211 signature error in the private kernel. */
    if (!failed && (lkl_sys_unlink("/lib/firmware/regulatory.db.p7s") ||
                    lcompat_wireless_reload_regdb() != -LKL_ENODATA))
        failed = 1;
    (void)lkl_sys_mkdir("/sys", 0755);
    if (lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL))
        failed = 1;
    const char *paths[] = {"/sys/bus/usb/drivers/rtw88_8822bu",
                           "/sys/bus/pci/drivers/rtw88_8822be",
                           "/sys/bus/sdio/drivers/rtw88_8822bs"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        long fd = lkl_sys_open(paths[i], LKL_O_RDONLY, 0);
        if (fd < 0)
            failed = 1;
        else
            lkl_sys_close((unsigned int)fd);
    }
    if (lkl_sys_halt() < 0 || failed)
        return 1;
    lkl_cleanup();
    lcompat_log(
        "rtw88: upstream bus drivers registered and boot firmware verified");
    return 0;
}
