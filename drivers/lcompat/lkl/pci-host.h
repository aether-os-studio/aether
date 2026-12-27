#pragma once
#include <aether/device.h>
#include <aether/boot.h>
#include <stddef.h>

struct lkl_host_operations;
struct lcompat_pci;

int lcompat_pci_discover(const struct aether_bootstrap *boot, const char *path,
                         const char *const *aliases);
/* One LKL instance owns one PCI function and its DMA domain. */
int lcompat_pci_host_open(aether_handle_t devices, const char *slot,
                          struct lkl_host_operations *operations,
                          struct lcompat_pci **out);
/* Configure before starting LKL. */
void lcompat_pci_host_set_irq_interval(struct lcompat_pci *pci,
                                       unsigned int microseconds);
int lcompat_pci_host_reserve_ram(struct lcompat_pci *pci, size_t bytes);
void lcompat_pci_host_close(struct lcompat_pci *pci);
const struct aether_device_info *
lcompat_pci_identity(const struct lcompat_pci *pci);
int64_t lcompat_pci_gather(struct lcompat_pci *pci,
                           const unsigned long *addresses, size_t pages,
                           size_t page_size, bool iomem, uint32_t protections,
                           uint32_t cache);
