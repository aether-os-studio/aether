#ifndef KERNEL_BOOT_H
#define KERNEL_BOOT_H

#include <kernel/boot_info.h>

int boot_userspace(const struct boot_info *info);

#endif
