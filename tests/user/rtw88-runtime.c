#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl_host.h>
#include <lcompat/firmware.h>
#include <lcompat/wireless.h>

static int compare_image(const char *name) {
    char *host, *guest;
    if (asprintf(&host, "/usr/lib/firmware/%s", name) < 0)
        return 1;
    FILE *input = fopen(host, "rb");
    free(host);
    if (!input)
        return 1;
    if (asprintf(&guest, "/lib/firmware/%s", name) < 0) {
        fclose(input);
        return 1;
    }
    long fd = lkl_sys_open(guest, LKL_O_RDONLY, 0);
    free(guest);
    int failed = fd < 0;
    while (!failed) {
        char a[4096], b[sizeof(a)];
        size_t n = fread(a, 1, sizeof(a), input);
        long got = lkl_sys_read((unsigned int)fd, b, sizeof(b));
        failed = ferror(input) || got != (long)n || memcmp(a, b, n);
        if (!n)
            break;
    }
    if (fd >= 0)
        lkl_sys_close((unsigned int)fd);
    fclose(input);
    return failed;
}

static int check_firmware(void) {
    const char *list = "/usr/lib/lcompat/rtw88/firmware.list";
    if (lcompat_stage_firmware("/usr/lib/firmware", list) < 0)
        return 1;
    FILE *names = fopen(list, "r");
    if (!names)
        return 1;
    char *name = NULL;
    size_t space = 0, checked = 0;
    while (getline(&name, &space, names) > 0) {
        name[strcspn(name, "\n")] = 0;
        if (compare_image(name))
            break;
        ++checked;
    }
    int failed = !feof(names) || !checked;
    free(name);
    fclose(names);
    return failed;
}

int main(void) {
    if (lkl_init(&lkl_host_ops) || lkl_start_kernel("mem=96M"))
        return 1;
    int failed = check_firmware() || lcompat_wireless_reload_regdb() != 0;
    /* A successful ACK must come from cfg80211's signature check. Removing
     * only the private copy also tests propagation of a netlink error. */
    if (!failed && (lkl_sys_unlink("/lib/firmware/regulatory.db.p7s") ||
                    lcompat_wireless_reload_regdb() != -LKL_ENODATA))
        failed = 1;
    lkl_sys_mkdir("/sys", 0755);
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
    puts("rtw88: upstream bus drivers registered and disk firmware verified");
    return 0;
}
