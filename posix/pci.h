#ifndef POSIX_PCI_H
#define POSIX_PCI_H
#include <aether/types.h>

void posix_pci_publish(aether_handle_t authority);
int64_t posix_pci_open(aether_handle_t authority, uint64_t index,
                       uint64_t *length);

#define POSIX_PCI_SLOT_SIZE sizeof("ffff:ff:ff.f")
#define POSIX_PCI_ALIAS_SIZE                                                   \
    sizeof("pci:v00000000d00000000sv00000000sd00000000bc00sc00i00")

struct aether_device_info;
int64_t posix_pci_describe(aether_handle_t authority,
                           const struct aether_device_info *info,
                           char slot[POSIX_PCI_SLOT_SIZE],
                           char alias[POSIX_PCI_ALIAS_SIZE]);

#endif
