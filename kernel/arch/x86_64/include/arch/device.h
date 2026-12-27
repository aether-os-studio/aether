#ifndef ARCH_DEVICE_H
#define ARCH_DEVICE_H

#include <arch/platform.h>

bool x86_device_interrupt(uint32_t vector);
int arch_device_discover(const struct boot_info *boot);

#endif
