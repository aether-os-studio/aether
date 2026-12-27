#ifndef KERNEL_PCI_H
#define KERNEL_PCI_H

#include <kernel/boot_info.h>
#include <kernel/device.h>
#include <kernel/spinlock.h>

#define PCI_VENDOR 0x00
#define PCI_COMMAND 0x04
#define PCI_STATUS 0x06
#define PCI_CLASS_REVISION 0x08
#define PCI_HEADER_TYPE 0x0e
#define PCI_BAR_FIRST 0x10
#define PCI_BUS_NUMBERS 0x18
#define PCI_IO_BASE 0x1c
#define PCI_MEMORY_BASE 0x20
#define PCI_PREFETCH_BASE 0x24
#define PCI_PREFETCH_BASE_UPPER 0x28
#define PCI_PREFETCH_LIMIT_UPPER 0x2c
#define PCI_SUBSYSTEM 0x2c
#define PCI_CAPABILITIES 0x34
#define PCI_BRIDGE_CONTROL 0x3e

#define PCI_COMMAND_MEMORY 0x0002U
#define PCI_COMMAND_MASTER 0x0004U
#define PCI_STATUS_CAPABILITIES 0x0010U
#define PCI_HEADER_MULTIFUNCTION 0x80U
#define PCI_HEADER_BRIDGE 0x01U
#define PCI_VENDOR_NONE 0xffffU
#define PCI_CAP_EXPRESS 0x10U
#define PCI_CONFIG_SIZE AETHER_PCI_CONFIG_SPACE_SIZE

#define PCI_HOST_LIMIT 4

struct pci_controller;

/* How one kind of host reaches configuration space. Accesses are 1, 2 or 4
 * bytes, naturally aligned; `false` means nothing answered there. */
struct pci_controller_ops {
    bool (*read)(struct pci_controller *controller, uint8_t bus, uint8_t slot,
                 uint8_t function, uint16_t offset, uint8_t width,
                 uint32_t *value);
    bool (*write)(struct pci_controller *controller, uint8_t bus, uint8_t slot,
                  uint8_t function, uint16_t offset, uint8_t width,
                  uint32_t value);
    /* Optional: a function was found, before its windows are published. */
    void (*found)(struct pci_controller *controller, uint8_t bus, uint8_t slot,
                  uint8_t function, uint32_t identity);
};

struct pci_controller {
    const struct pci_controller_ops *ops;
    void *context;
    uint16_t segment;
    uint8_t bus_first;
    uint8_t bus_last;
    /* Firmware configured nothing: number the buses and place every BAR. */
    bool assign;
    /* Processor-to-bus windows; none means bus addresses are physical. */
    struct boot_pci_window windows[BOOT_MAX_PCI_WINDOWS];
    size_t window_count;
    struct device_dma_domain *domain;
};

/* Enumerate a host through its ops and publish what is behind it. */
int pci_controller_register(const struct boot_info *boot,
                            const struct pci_controller *controller);

/* Bring up a generic (ECAM) host; `domain` is shared by the hosts that DMA
 * to physical addresses directly. */
int pci_host_register(const struct boot_info *boot,
                      const struct boot_device *device,
                      struct device_dma_domain **domain);

int pci_ecam_register(const struct boot_info *boot,
                      const struct boot_device *device,
                      struct device_dma_domain **domain);

/* Identity-mapped, cache-coherent DMA, for hosts without translation. */
extern const struct device_dma_ops pci_direct_dma_ops;

#endif
