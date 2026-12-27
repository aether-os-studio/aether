#include <arch/device.h>
#include <arch/io.h>
#include <arch/platform.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/pci.h>

int arch_device_discover(const struct boot_info *boot) {
    if (boot == NULL)
        return AETHER_INVALID;
    struct device_dma_domain *domain = NULL;
    /* The PS/2 controller, which nothing above this line will ever report. */
    if (io_read8(0x64) != 0xffU) {
        const struct device_descriptor ps2 = {
            /* 0x60 is the data port both devices share and 0x64 is the command
               and status port, so the range is the controller's and not the
               keyboard's -- a driver holding only 0x60 could not tell a
               keyboard's byte from a mouse's, and telling them apart is the
               first thing it has to do. */
            .info = {.address = 0x60,
                     .size = 5,
                     .kind = AETHER_DEVICE_PS2,
                     .resource = AETHER_DEVICE_RESOURCE_IOPORT,
                     .interrupt_count = 2},
            .flags = DEVICE_EXCLUSIVE,
            .interrupts = {1, 12}};
        int result = device_register(&ps2);
        if (result != AETHER_OK)
            return result;
    }
    for (size_t index = 0; index < boot->device_count; ++index) {
        const struct boot_device *device = &boot->devices[index];
        if (device->kind == BOOT_DEVICE_SERIAL) {
            if (device->resource_count != 1 ||
                device->resources[0].type != BOOT_RESOURCE_IOPORT ||
                device->resources[0].size < 8 ||
                !range_valid(device->resources[0].base,
                             device->resources[0].size, UINT64_C(65536)))
                return AETHER_INVALID;
            const struct device_descriptor descriptor = {
                .info = {.address = device->resources[0].base,
                         .size = device->resources[0].size,
                         .kind = AETHER_DEVICE_NS16550,
                         .resource = AETHER_DEVICE_RESOURCE_IOPORT},
                .flags = DEVICE_EXCLUSIVE};
            int result = device_register(&descriptor);
            if (result != AETHER_OK)
                return result;
            continue;
        }
        if (device->kind != BOOT_DEVICE_PCI_HOST)
            continue;
        int result = pci_host_register(boot, device, &domain);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}
