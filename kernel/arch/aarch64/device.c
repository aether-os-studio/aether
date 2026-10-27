#include <arch/device.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/pci.h>

static bool virtio_present(const struct device_descriptor *descriptor) {
    volatile uint32_t *registers = phys_to_virt(descriptor->info.address);
    uint32_t magic = registers[0];
    arch_barrier();
    return magic == UINT32_C(0x74726976) && registers[2] != 0 &&
           registers[1] == 2;
}

static bool virtio_quiesce(const struct device_descriptor *descriptor) {
    if (!virtio_present(descriptor))
        return true;
    volatile uint32_t *registers = phys_to_virt(descriptor->info.address);
    registers[0x70 / 4] = 0;
    arch_barrier();
    uint64_t start = arch_time_ns();
    while (registers[0x70 / 4] != 0) {
        if (arch_time_ns() - start > UINT64_C(1000000000))
            return false;
        arch_relax();
    }
    return true;
}

static const struct device_ops virtio_ops = {.present = virtio_present,
                                             .quiesce = virtio_quiesce,
                                             .resume = virtio_present};

/* QEMU virt is DMA coherent with no IOMMU; a Pi needs its own domain. */
static int dma_map(void *context, uint64_t physical, size_t size,
                   uint64_t *address) {
    (void)context;
    if (!range_valid(physical, size, PHYSICAL_LIMIT))
        return AETHER_INVALID;
    *address = physical;
    return AETHER_OK;
}

static void dma_unmap(void *context, uint64_t address, size_t size) {
    (void)context;
    (void)address;
    (void)size;
}

static void dma_sync(void *context, void *address, size_t length,
                     uint32_t direction) {
    (void)context;
    (void)address;
    (void)length;
    (void)direction;
    arch_barrier();
}

static const struct device_dma_ops dma_ops = {
    .coherent = true, .map = dma_map, .unmap = dma_unmap, .sync = dma_sync};

static bool overlaps_memory(const struct boot_info *boot,
                            const struct boot_resource *resource) {
    for (size_t bank = 0; bank < boot->memory_count; ++bank)
        if (resource->base <
                boot->memory[bank].base + boot->memory[bank].size &&
            boot->memory[bank].base < resource->base + resource->size)
            return true;
    return false;
}

static int register_mmio(const struct boot_info *boot,
                         const struct boot_device *device,
                         struct device_dma_domain **domain) {
    bool serial = device->kind == BOOT_DEVICE_SERIAL;
    const struct boot_resource *registers = &device->resources[0];
    if (device->resource_count < 1 || registers->type != BOOT_RESOURCE_MMIO ||
        registers->size < (serial ? 0x20U : 0x200U) ||
        !range_valid(registers->base, registers->size, DEVICE_LIMIT))
        return AETHER_INVALID;
    if (overlaps_memory(boot, registers))
        return AETHER_DENIED;
    if (!serial && *domain == NULL) {
        *domain = device_dma_domain_create(device_dma_budget(), &dma_ops, NULL);
        if (*domain == NULL)
            return AETHER_NO_MEMORY;
    }
    /* SPCR interface types 3, 0x0d and 0x0e, or a DT "arm,pl011". */
    bool pl011 =
        serial && (device->identifier == 3 || device->identifier == 0x0d ||
                   device->identifier == 0x0e);
    uint32_t serial_flags =
        ((uint32_t)device->register_shift << AETHER_DEVICE_SERIAL_SHIFT_BITS) |
        (device->register_width == 4 ? AETHER_DEVICE_SERIAL_WIDTH32 : 0);
    const struct device_descriptor descriptor = {
        .info = {.address = registers->base,
                 .size = registers->size,
                 .kind = !serial ? AETHER_DEVICE_VIRTIO_MMIO
                         : pl011 ? AETHER_DEVICE_PL011
                                 : AETHER_DEVICE_NS16550,
                 .flags = serial && !pl011 ? serial_flags : 0,
                 .resource = AETHER_DEVICE_RESOURCE_MMIO},
        .ops = serial ? NULL : &virtio_ops,
        .dma_domain = serial ? NULL : *domain,
        .flags = serial ? DEVICE_EXCLUSIVE : 0,
        .protections = AETHER_PROT_READ | AETHER_PROT_WRITE};
    return device_register(&descriptor);
}

int arch_device_discover(const struct boot_info *boot) {
    if (boot == NULL)
        return AETHER_INVALID;
    struct device_dma_domain *domain = NULL;
    bool serial_seen = false;
    for (size_t index = 0; index < boot->device_count; ++index) {
        const struct boot_device *device = &boot->devices[index];
        int result = AETHER_OK;
        if (device->kind == BOOT_DEVICE_SERIAL) {
            /* The first UART is the console; the rest are not ours to give. */
            if (serial_seen)
                continue;
            serial_seen = true;
            result = register_mmio(boot, device, &domain);
        } else if (device->kind == BOOT_DEVICE_VIRTIO_MMIO) {
            result = register_mmio(boot, device, &domain);
        } else if (device->kind == BOOT_DEVICE_PCI_HOST &&
                   device->pci_controller == BOOT_PCI_BRCMSTB) {
            /* An empty slot or a dead link costs the bus, not the boot. */
            result = pci_brcmstb_register(boot, device);
            if (result != AETHER_OK)
                log_printf(LOG_WARN, "pcie-brcmstb: host skipped (%d)", result);
            result = AETHER_OK;
        } else if (device->kind == BOOT_DEVICE_PCI_HOST) {
            result = pci_host_register(boot, device, &domain);
        }
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}
