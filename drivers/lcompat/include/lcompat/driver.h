#pragma once
#include <aether/types.h>

/* Probe the module_pci_driver descriptors linked into this executable.
 * The driver calls remove on shutdown or failure, before leaving its process.
 */
int lcompat_pci_probe(aether_handle_t authority);
void lcompat_pci_remove(void);

struct lcompat_watchdog_service {
    uint32_t major;
    const char *node_prefix;
};
/* The driver owns the service description for the lifetime of the endpoint.
 * Returns AETHER_NOT_FOUND when no hardware registered with the class. */
int lcompat_watchdog_publish(aether_handle_t bus,
                             struct lcompat_watchdog_service *service);
