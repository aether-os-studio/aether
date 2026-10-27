#include <arch/platform.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/pci.h>

#define ECAM_FUNCTION_SIZE UINT64_C(0x1000)
#define ECAM_DEVICE_SIZE (8 * ECAM_FUNCTION_SIZE)
#define ECAM_BUS_SIZE (32 * ECAM_DEVICE_SIZE)

/* The window as the kernel reads it, through the direct map. */
struct ecam {
    uintptr_t base;
    uint8_t bus;
};

static struct ecam hosts[PCI_HOST_LIMIT];
static size_t host_count;

static volatile uint8_t *ecam_address(const struct pci_controller *controller,
                                      uint8_t bus, uint8_t slot,
                                      uint8_t function, uint16_t offset) {
    const struct ecam *host = controller->context;
    return (volatile uint8_t *)(host->base +
                                (uint64_t)(bus - host->bus) * ECAM_BUS_SIZE +
                                (uint64_t)slot * ECAM_DEVICE_SIZE +
                                (uint64_t)function * ECAM_FUNCTION_SIZE +
                                offset);
}

static bool ecam_read(struct pci_controller *controller, uint8_t bus,
                      uint8_t slot, uint8_t function, uint16_t offset,
                      uint8_t width, uint32_t *value) {
    volatile uint8_t *at =
        ecam_address(controller, bus, slot, function, offset);
    if (width == 1)
        *value = *at;
    else if (width == 2)
        *value = *(volatile uint16_t *)at;
    else
        *value = *(volatile uint32_t *)at;
    arch_barrier();
    return true;
}

static bool ecam_write(struct pci_controller *controller, uint8_t bus,
                       uint8_t slot, uint8_t function, uint16_t offset,
                       uint8_t width, uint32_t value) {
    volatile uint8_t *at =
        ecam_address(controller, bus, slot, function, offset);
    arch_barrier();
    if (width == 1)
        *at = (uint8_t)value;
    else if (width == 2)
        *(volatile uint16_t *)at = (uint16_t)value;
    else
        *(volatile uint32_t *)at = value;
    arch_barrier();
    return true;
}

static const struct pci_controller_ops ecam_ops = {.read = ecam_read,
                                                   .write = ecam_write};

int pci_ecam_register(const struct boot_info *boot,
                      const struct boot_device *device,
                      struct device_dma_domain **domain) {
    if (device->resource_count != 1 ||
        device->resources[0].type != BOOT_RESOURCE_MMIO ||
        device->pci_bus_end < device->pci_bus ||
        !range_valid(device->resources[0].base, device->resources[0].size,
                     PHYSICAL_LIMIT))
        return AETHER_INVALID;
    uint64_t base = device->resources[0].base;
    uint64_t size = device->resources[0].size;
    uint64_t buses = (uint64_t)device->pci_bus_end - device->pci_bus + 1;
    if (size < buses * ECAM_BUS_SIZE)
        return AETHER_INVALID;
    if (host_count == PCI_HOST_LIMIT)
        return AETHER_LIMIT;
    /* Read-only: drivers only read capabilities back out of it. */
    const struct device_descriptor descriptor = {
        .info = {.address = base,
                 .size = size,
                 .kind = AETHER_DEVICE_PCI_HOST,
                 .resource = AETHER_DEVICE_RESOURCE_PCI_CONFIG,
                 .pci_segment = device->pci_segment,
                 .pci_bus = device->pci_bus},
        .protections = AETHER_PROT_READ};
    int result = device_register(&descriptor);
    if (result != AETHER_OK)
        return result;
    if (*domain == NULL) {
        *domain = device_dma_domain_create(device_dma_budget(),
                                           &pci_direct_dma_ops, NULL);
        if (*domain == NULL)
            return AETHER_NO_MEMORY;
    }
    struct ecam *host = &hosts[host_count++];
    *host = (struct ecam){.base = (uintptr_t)phys_to_virt(base),
                          .bus = device->pci_bus};
    struct pci_controller controller = {.ops = &ecam_ops,
                                        .context = host,
                                        .segment = device->pci_segment,
                                        .bus_first = device->pci_bus,
                                        .bus_last = device->pci_bus_end,
                                        .window_count =
                                            device->pci_outbound_count,
                                        .domain = *domain};
    for (size_t index = 0; index < device->pci_outbound_count; ++index)
        controller.windows[index] = device->pci_outbound[index];
    return pci_controller_register(boot, &controller);
}
