#include <arch/device.h>
#include <arch/io.h>
#include <arch/platform.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/log.h>

#define PCI_FUNCTION_SIZE UINT64_C(0x1000)
#define PCI_DEVICE_SIZE (8 * PCI_FUNCTION_SIZE)
#define PCI_BUS_SIZE (32 * PCI_DEVICE_SIZE)

#define PCI_VENDOR 0x00
#define PCI_COMMAND 0x04
#define PCI_HEADER_TYPE 0x0e
#define PCI_SUBSYSTEM 0x2c
#define PCI_BAR_FIRST 0x10
#define PCI_BAR_COUNT 6

#define PCI_COMMAND_MEMORY 0x0002U
#define PCI_COMMAND_MASTER 0x0004U
#define PCI_HEADER_MULTIFUNCTION 0x80U
#define PCI_VENDOR_NONE 0xffffU
#define PCI_VENDOR_VIRTIO 0x1af4U
#define PCI_BAR_SPACE_IO 0x1U
#define PCI_BAR_TYPE_MASK 0x6U
#define PCI_BAR_TYPE_64 0x4U
#define PCI_BAR_ADDRESS_MASK UINT32_C(0xfffffff0)

#define PCI_HOST_LIMIT 4

/* The configuration window is a device like any other and reaches memory
 * through the direct map, so the address kept here is the one the kernel reads
 * it at rather than the one the firmware handed over. */
struct pci_host {
    uintptr_t ecam;
    uint16_t segment;
    uint8_t bus;
};

static struct pci_host pci_hosts[PCI_HOST_LIMIT];
static size_t pci_host_count;

static volatile uint8_t *pci_function(const struct pci_host *host, uint8_t bus,
                                      uint8_t slot, uint8_t function) {
    return (volatile uint8_t *)(host->ecam +
                                (uint64_t)(bus - host->bus) * PCI_BUS_SIZE +
                                (uint64_t)slot * PCI_DEVICE_SIZE +
                                (uint64_t)function * PCI_FUNCTION_SIZE);
}

static uint8_t pci_read8(volatile uint8_t *function, size_t offset) {
    uint8_t value = *(volatile uint8_t *)(function + offset);
    arch_barrier();
    return value;
}

static uint32_t pci_read32(volatile uint8_t *function, size_t offset) {
    uint32_t value = *(volatile uint32_t *)(function + offset);
    arch_barrier();
    return value;
}

static void pci_write32(volatile uint8_t *function, size_t offset,
                        uint32_t value) {
    arch_barrier();
    *(volatile uint32_t *)(function + offset) = value;
    arch_barrier();
}

/* A window's size is not recorded anywhere; the only way to ask is to write all
 * ones over the address and see which bits the device leaves clear. */
static int pci_bar_size(volatile uint8_t *function, size_t offset,
                        uint64_t *address, uint64_t *size, bool *wide) {
    *wide = false;
    uint32_t low = pci_read32(function, offset);
    /* A window nothing is behind reads back as zero, and an I/O window is a
     * port range rather than memory; neither is a BAR this can publish. */
    if (low == 0 || (low & PCI_BAR_SPACE_IO) != 0)
        return AETHER_NOT_SUPPORTED;
    *wide = (low & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64;
    uint32_t high = *wide ? pci_read32(function, offset + 4) : 0;
    uint32_t command = pci_read32(function, PCI_COMMAND);
    pci_write32(function, PCI_COMMAND,
                command & ~(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER));
    pci_write32(function, offset, UINT32_MAX);
    if (*wide)
        pci_write32(function, offset + 4, UINT32_MAX);
    uint32_t sized_low = pci_read32(function, offset);
    uint32_t sized_high = *wide ? pci_read32(function, offset + 4) : 0;
    pci_write32(function, offset, low);
    if (*wide)
        pci_write32(function, offset + 4, high);
    pci_write32(function, PCI_COMMAND, command);
    uint64_t base = (uint64_t)(low & PCI_BAR_ADDRESS_MASK);
    if (*wide)
        base |= (uint64_t)high << 32;

    uint64_t size_value;
    if (*wide) {
        uint64_t mask = (uint64_t)(sized_low & PCI_BAR_ADDRESS_MASK) |
                        ((uint64_t)sized_high << 32);
        if (mask == 0)
            return AETHER_NOT_SUPPORTED;
        size_value = ~mask + 1;
    } else {
        uint32_t mask = sized_low & PCI_BAR_ADDRESS_MASK;
        if (mask == 0)
            return AETHER_NOT_SUPPORTED;
        size_value = (uint64_t)(~mask + 1);
    }
    *address = base;
    *size = size_value;
    /* A window the firmware never assigned is one nothing has claimed, and
     * publishing it would hand out an address that is not this device's. */
    return base == 0 ? AETHER_NOT_FOUND : AETHER_OK;
}

static struct pci_host *pci_host_for(uint16_t segment) {
    for (size_t index = 0; index < pci_host_count; ++index)
        if (pci_hosts[index].segment == segment)
            return &pci_hosts[index];
    return NULL;
}

/* Stopping a PCI function means taking away its bus master bit: a device that
 * cannot start a transaction cannot write into memory any more. */
static bool pci_quiesce(const struct device_descriptor *descriptor) {
    struct pci_host *host = pci_host_for(descriptor->info.pci_segment);
    if (host == NULL)
        return true;
    volatile uint8_t *function =
        pci_function(host, descriptor->info.pci_bus, descriptor->info.pci_slot,
                     descriptor->info.pci_function);
    uint32_t command = pci_read32(function, PCI_COMMAND);
    pci_write32(function, PCI_COMMAND,
                command & ~(PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY));
    arch_barrier();
    return (pci_read32(function, PCI_COMMAND) &
            (PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY)) == 0;
}

static bool pci_present(const struct device_descriptor *descriptor) {
    struct pci_host *host = pci_host_for(descriptor->info.pci_segment);
    if (host == NULL)
        return false;
    volatile uint8_t *function =
        pci_function(host, descriptor->info.pci_bus, descriptor->info.pci_slot,
                     descriptor->info.pci_function);
    return (uint16_t)(pci_read32(function, PCI_VENDOR) & 0xffffU) !=
           PCI_VENDOR_NONE;
}

/* Starting a function again means giving back what stopping it took away. */
static bool pci_resume(const struct device_descriptor *descriptor) {
    struct pci_host *host = pci_host_for(descriptor->info.pci_segment);
    if (host == NULL)
        return false;
    volatile uint8_t *function =
        pci_function(host, descriptor->info.pci_bus, descriptor->info.pci_slot,
                     descriptor->info.pci_function);
    uint32_t wanted = PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY;
    pci_write32(function, PCI_COMMAND,
                pci_read32(function, PCI_COMMAND) | wanted);
    arch_barrier();
    return (pci_read32(function, PCI_COMMAND) & wanted) == wanted;
}

static const struct device_ops pci_ops = {
    .present = pci_present, .quiesce = pci_quiesce, .resume = pci_resume};

/* There is no IOMMU in this configuration, so a device's view of memory is the
 * physical addresses themselves, and the caches are coherent with DMA: nothing
 * to translate and nothing to flush. */
static int direct_dma_map(void *context, uint64_t physical, size_t size,
                          uint64_t *address) {
    (void)context;
    if (!range_valid(physical, size, PHYSICAL_LIMIT))
        return AETHER_INVALID;
    *address = physical;
    return AETHER_OK;
}

static void direct_dma_unmap(void *context, uint64_t address, size_t size) {
    (void)context;
    (void)address;
    (void)size;
}

static void direct_dma_sync(void *context, void *address, size_t length,
                            uint32_t direction) {
    (void)context;
    (void)address;
    (void)length;
    (void)direction;
}

static const struct device_dma_ops direct_dma_ops = {.coherent = true,
                                                     .map = direct_dma_map,
                                                     .unmap = direct_dma_unmap,
                                                     .sync = direct_dma_sync};

/* What one pass over the bus carries with it. */
struct pci_scan {
    const struct boot_info *boot;
    const struct pci_host *host;
    struct device_dma_domain *domain;
};

/* A window that overlaps RAM is not a device's window: the firmware either
 * never assigned it or the table was read wrong, and publishing it would let a
 * driver write over memory. */
static bool window_is_hardware(const struct boot_info *boot, uint64_t base,
                               uint64_t size) {
    uint64_t start = ALIGN_DOWN(base, PAGE_SIZE);
    uint64_t end = ALIGN_UP(base + size, PAGE_SIZE);
    for (size_t index = 0; index < boot->memory_count; ++index) {
        if (start < boot->memory[index].base + boot->memory[index].size &&
            boot->memory[index].base < end)
            return false;
    }
    return true;
}

static int register_bars(struct pci_scan *scan, uint8_t bus, uint8_t slot,
                         uint8_t function, uint16_t device_id) {
    volatile uint8_t *window = pci_function(scan->host, bus, slot, function);
    uint32_t subsystem = pci_read32(window, PCI_SUBSYSTEM);
    for (size_t bar = 0; bar < PCI_BAR_COUNT;) {
        uint64_t address = 0;
        uint64_t size = 0;
        bool wide = false;
        int result = pci_bar_size(window, PCI_BAR_FIRST + bar * 4, &address,
                                  &size, &wide);
        /* A 64-bit window is two BAR registers wide, so its upper half is not
         * a BAR of its own and the next one is two on either way. */
        size_t step = wide ? 2 : 1;
        if (result != AETHER_OK) {
            if (result != AETHER_NOT_SUPPORTED && result != AETHER_NOT_FOUND)
                return result;
            bar += step;
            continue;
        }
        bar += step;
        /* The window has to be somewhere a page table can point at, which is
         * DEVICE_LIMIT and not the smaller window this kernel keeps memory and
         * DMA addresses in. */
        if (!range_valid(address, size, DEVICE_LIMIT)) {
            log_printf(LOG_WARN,
                       "pci bus %u slot %u function %u bar %u address %llx "
                       "size %llx is out of reach",
                       bus, slot, function, (unsigned int)(bar - step),
                       (unsigned long long)address, (unsigned long long)size);
            continue;
        }
        if (!window_is_hardware(scan->boot, address, size))
            continue;
        if (scan->domain == NULL) {
            /* One domain for the bus, and a budget that is the machine's
             * memory rather than a constant -- see `device_dma_budget`. */
            scan->domain = device_dma_domain_create(device_dma_budget(),
                                                    &direct_dma_ops, NULL);
            if (scan->domain == NULL)
                return AETHER_NO_MEMORY;
        }
        const struct device_descriptor descriptor = {
            .info = {.address = address,
                     .size = size,
                     .kind = AETHER_DEVICE_PCI_BAR,
                     .resource = AETHER_DEVICE_RESOURCE_MMIO,
                     .pci_segment = scan->host->segment,
                     .pci_bus = bus,
                     .pci_slot = slot,
                     .pci_function = function,
                     .pci_bar = (uint8_t)(bar - step),
                     .pci_vendor = PCI_VENDOR_VIRTIO,
                     .pci_device = device_id,
                     .pci_subsystem_vendor = (uint16_t)(subsystem & 0xffffU),
                     .pci_subsystem_device = (uint16_t)(subsystem >> 16)},
            .ops = &pci_ops,
            .dma_domain = scan->domain,
            .protections = AETHER_PROT_READ | AETHER_PROT_WRITE};
        result = device_register(&descriptor);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}

/* Only the devices this kernel already recognises are published, the same way a
 * virtio-mmio window is recognised by the magic in it. */
static int scan_bus(struct pci_scan *scan, uint8_t bus) {
    for (uint8_t slot = 0; slot < 32; ++slot) {
        for (uint8_t function = 0; function < 8; ++function) {
            volatile uint8_t *window =
                pci_function(scan->host, bus, slot, function);
            uint32_t identity = pci_read32(window, PCI_VENDOR);
            if ((uint16_t)(identity & 0xffffU) != PCI_VENDOR_VIRTIO)
                continue;
            int result = register_bars(scan, bus, slot, function,
                                       (uint16_t)(identity >> 16));
            if (result != AETHER_OK)
                return result;
            /* A function 0 that is not part of a multifunction device is the
             * only function there is; the rest read back as absent anyway, so
             * this only saves the reads. */
            if (function == 0 && (pci_read8(window, PCI_HEADER_TYPE) &
                                  PCI_HEADER_MULTIFUNCTION) == 0)
                break;
        }
    }
    return AETHER_OK;
}

static int register_pci_host(const struct boot_info *boot,
                             const struct boot_device *device,
                             struct device_dma_domain **domain) {
    if (device->resource_count != 1 ||
        device->resources[0].type != BOOT_RESOURCE_MMIO ||
        device->pci_bus_end < device->pci_bus ||
        !range_valid(device->resources[0].base, device->resources[0].size,
                     PHYSICAL_LIMIT))
        return AETHER_INVALID;
    uint64_t ecam = device->resources[0].base;
    uint64_t size = device->resources[0].size;
    uint64_t buses = (uint64_t)device->pci_bus_end - device->pci_bus + 1;
    if (size < buses * PCI_BUS_SIZE)
        return AETHER_INVALID;
    if (pci_host_count == PCI_HOST_LIMIT)
        return AETHER_LIMIT;
    /* Read-only: the kernel sizes BARs during discovery, before there is a
     * driver to race with, and a driver only ever needs to read a function's
     * capabilities back out of its configuration space. */
    const struct device_descriptor descriptor = {
        .info = {.address = ecam,
                 .size = size,
                 .kind = AETHER_DEVICE_PCI_HOST,
                 .resource = AETHER_DEVICE_RESOURCE_PCI_CONFIG,
                 .pci_segment = device->pci_segment,
                 .pci_bus = device->pci_bus},
        .protections = AETHER_PROT_READ};
    int result = device_register(&descriptor);
    if (result != AETHER_OK)
        return result;
    pci_hosts[pci_host_count++] =
        (struct pci_host){.ecam = (uintptr_t)phys_to_virt(ecam),
                          .segment = device->pci_segment,
                          .bus = device->pci_bus};
    struct pci_scan scan = {.boot = boot,
                            .host = &pci_hosts[pci_host_count - 1],
                            .domain = *domain};
    for (uint8_t bus = device->pci_bus;; ++bus) {
        result = scan_bus(&scan, bus);
        if (result != AETHER_OK)
            return result;
        if (bus == device->pci_bus_end)
            break;
    }
    *domain = scan.domain;
    return AETHER_OK;
}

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
        int result = register_pci_host(boot, device, &domain);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}
