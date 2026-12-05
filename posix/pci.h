#ifndef POSIX_PCI_H
#define POSIX_PCI_H
#include <aether/types.h>

void posix_pci_publish(aether_handle_t authority);
int64_t posix_pci_open(aether_handle_t authority, uint64_t index,
                       uint64_t *length);

#endif
