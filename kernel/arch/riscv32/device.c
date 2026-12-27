#include <arch/device.h>
#include <aether/device.h>
#include <kernel/device.h>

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
    arch_barrier();
}

static void dma_sync(void *context, void *address, size_t length,
                     uint32_t direction) {
    (void)context;
    (void)address;
    (void)length;
    (void)direction;
    /* QEMU virt is coherent; non-coherent platforms need a cache maintenance
     * domain. */
    arch_barrier();
}

static const struct device_dma_ops dma_ops = {
    .map = dma_map, .unmap = dma_unmap, .sync = dma_sync};

int arch_device_discover(const struct boot_info *boot) {
    struct device_dma_domain *domain = NULL;
    for (size_t index = 0; index < boot->device_count; ++index) {
        const struct boot_device *device = &boot->devices[index];
        bool serial = device->kind == BOOT_DEVICE_SERIAL;
        if (!serial && device->kind != BOOT_DEVICE_VIRTIO_MMIO)
            continue;
        if (device->resource_count != 1 ||
            device->resources[0].type != BOOT_RESOURCE_MMIO ||
            device->resources[0].size < (serial ? 8U : 0x200U) ||
            !range_valid(device->resources[0].base, device->resources[0].size,
                         PHYSICAL_LIMIT))
            return AETHER_INVALID;

        const struct boot_resource *registers = &device->resources[0];
        for (size_t bank = 0; bank < boot->memory_count; ++bank)
            if (registers->base <
                    boot->memory[bank].base + boot->memory[bank].size &&
                boot->memory[bank].base < registers->base + registers->size)
                return AETHER_DENIED;
        if (!serial) {
            volatile uint32_t *mmio = phys_to_virt(registers->base);
            arch_barrier();
            if (mmio[0] == UINT32_C(0x74726976) && mmio[2] == 4) {
                /* The entropy source has kernel-owned DMA buffers. Never
                 * publish its MMIO to another driver, even if setup fails. */
                (void)riscv_random_init(registers->base);
                continue;
            }
        }

        if (!serial && domain == NULL) {
            domain =
                device_dma_domain_create(device_dma_budget(), &dma_ops, NULL);
            if (domain == NULL)
                return AETHER_NO_MEMORY;
        }

        const struct device_descriptor descriptor = {
            .info = {.address = registers->base,
                     .size = registers->size,
                     .kind = serial ? AETHER_DEVICE_NS16550
                                    : AETHER_DEVICE_VIRTIO_MMIO,
                     .flags = serial ? ((uint32_t)device->register_shift
                                        << AETHER_DEVICE_SERIAL_SHIFT_BITS) |
                                           (device->register_width == 4
                                                ? AETHER_DEVICE_SERIAL_WIDTH32
                                                : 0)
                                     : 0,
                     .resource = AETHER_DEVICE_RESOURCE_MMIO},
            .ops = serial ? NULL : &virtio_ops,
            .dma_domain = serial ? NULL : domain,
            .flags = serial ? DEVICE_EXCLUSIVE : 0,
            .protections = AETHER_PROT_READ | AETHER_PROT_WRITE};

        int result = device_register(&descriptor);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}
