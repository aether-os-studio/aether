#ifndef ARCH_DEVICE_H
#define ARCH_DEVICE_H
#include <arch/platform.h>
int arch_device_discover(const struct boot_info *boot);
/* The BCM2711 PCIe root complex (Raspberry Pi 4/400). */
int pci_brcmstb_register(const struct boot_info *boot,
                         const struct boot_device *device);
#endif
