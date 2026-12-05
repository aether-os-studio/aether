#pragma once
#include <linux/device.h>
#include <linux/pci_ids.h>

#define PCI_ANY_ID (~0U)
struct pci_device_id {
    u32 vendor, device, subvendor, subdevice, class, class_mask;
    unsigned long driver_data;
};
#define PCI_DEVICE(v, d)                                                       \
    .vendor = (v), .device = (d), .subvendor = PCI_ANY_ID,                     \
    .subdevice = PCI_ANY_ID

struct pci_dev {
    struct device dev;
    u16 vendor, device, subsystem_vendor, subsystem_device;
    u32 class;
};
struct pci_driver {
    const char *name;
    const struct pci_device_id *id_table;
    int (*probe)(struct pci_dev *, const struct pci_device_id *);
    void (*remove)(struct pci_dev *);
};

#define module_pci_driver(driver)                                              \
    static const struct pci_driver *const lcompat_module_##driver              \
        __attribute__((used, section("lcompat_pci_drivers"))) = &(driver)

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids,
                                         const struct pci_dev *dev);
int pci_enable_device(struct pci_dev *dev);
void pci_disable_device(struct pci_dev *dev);
int pci_request_region(struct pci_dev *dev, int bar, const char *name);
void pci_release_region(struct pci_dev *dev, int bar);
void *pci_ioremap_bar(struct pci_dev *dev, int bar);
int pci_read_config_byte(struct pci_dev *dev, int offset, u8 *value);
int pci_write_config_byte(struct pci_dev *dev, int offset, u8 value);
int pci_write_config_word(struct pci_dev *dev, int offset, u16 value);
