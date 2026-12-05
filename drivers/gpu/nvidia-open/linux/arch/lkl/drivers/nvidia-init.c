// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <asm/nvidia-init.h>

static int rm_status __initdata = -ENODEV;
static int modeset_status __initdata = -ENODEV;

int __init lkl_nvidia_load(const char *module, int (*initialize)(void)) {
    int status;
    if (strcmp(module, "nvidia") && rm_status)
        return rm_status;
    if (!strcmp(module, "nvidia_drm") && modeset_status)
        return modeset_status;

    status = initialize();
    if (status)
        pr_err("nvidia-open: %s init failed (%d)\n", module, status);
    else
        pr_info("nvidia-open: %s initialized\n", module);
    if (!strcmp(module, "nvidia"))
        rm_status = status;
    else if (!strcmp(module, "nvidia_modeset"))
        modeset_status = status;
    return status;
}
