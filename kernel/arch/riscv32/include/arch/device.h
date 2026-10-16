#ifndef ARCH_DEVICE_H
#define ARCH_DEVICE_H

#include <arch/platform.h>

int arch_device_discover(const struct boot_info *boot);
bool riscv_random_init(uint64_t physical);

#endif
