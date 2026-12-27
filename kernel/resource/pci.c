#include <arch/platform.h>
#include <aether/device.h>
#include <aether/types.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/pci.h>

#define PCI_BAR_COUNT 6
#define PCI_BAR_SPACE_IO 0x1U
#define PCI_BAR_TYPE_MASK 0x6U
#define PCI_BAR_TYPE_64 0x4U
#define PCI_BAR_ADDRESS_MASK UINT32_C(0xfffffff0)
#define PCI_COMMAND_IO 0x0001U
#define PCI_CAP_LIST_LIMIT 48
#define PCI_EXPRESS_ROOT_PORT 4U
#define PCI_EXPRESS_DOWNSTREAM 6U
#define PCI_BRIDGE_ALIGNMENT UINT64_C(0x100000)

static struct pci_controller controllers[PCI_HOST_LIMIT];
static size_t controller_count;

struct pci_location {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
};

static bool config_read(struct pci_controller *controller,
                        struct pci_location at, uint16_t offset, uint8_t width,
                        uint32_t *value) {
    *value = width == 4 ? UINT32_MAX : (UINT32_C(1) << (width * 8)) - 1;
    if (at.bus < controller->bus_first || at.bus > controller->bus_last ||
        at.slot >= 32 || at.function >= 8 || offset >= PCI_CONFIG_SIZE ||
        offset % width != 0)
        return false;
    return controller->ops->read(controller, at.bus, at.slot, at.function,
                                 offset, width, value);
}

static void config_write(struct pci_controller *controller,
                         struct pci_location at, uint16_t offset, uint8_t width,
                         uint32_t value) {
    if (at.bus < controller->bus_first || at.bus > controller->bus_last ||
        offset >= PCI_CONFIG_SIZE || offset % width != 0)
        return;
    (void)controller->ops->write(controller, at.bus, at.slot, at.function,
                                 offset, width, value);
}

/* Absent functions read back as all ones, which is what callers test for. */
static uint32_t read32(struct pci_controller *controller,
                       struct pci_location at, uint16_t offset) {
    uint32_t value;
    (void)config_read(controller, at, offset, 4, &value);
    return value;
}

static uint16_t read16(struct pci_controller *controller,
                       struct pci_location at, uint16_t offset) {
    uint32_t value;
    (void)config_read(controller, at, offset, 2, &value);
    return (uint16_t)value;
}

static uint8_t read8(struct pci_controller *controller, struct pci_location at,
                     uint16_t offset) {
    uint32_t value;
    (void)config_read(controller, at, offset, 1, &value);
    return (uint8_t)value;
}

static struct pci_location location_of(const struct device_descriptor *d) {
    return (struct pci_location){.bus = d->info.pci_bus,
                                 .slot = d->info.pci_slot,
                                 .function = d->info.pci_function};
}

/* Stopping a function takes its bus master bit: it can no longer write
 * into memory. */
static bool pci_quiesce(const struct device_descriptor *descriptor) {
    struct pci_controller *controller = descriptor->context;
    struct pci_location at = location_of(descriptor);
    uint16_t command = read16(controller, at, PCI_COMMAND);
    config_write(controller, at, PCI_COMMAND, 2,
                 command & ~(PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY));
    return (read16(controller, at, PCI_COMMAND) &
            (PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY)) == 0;
}

static bool pci_present(const struct device_descriptor *descriptor) {
    return (uint16_t)read32(descriptor->context, location_of(descriptor),
                            PCI_VENDOR) != PCI_VENDOR_NONE;
}

static bool pci_resume(const struct device_descriptor *descriptor) {
    struct pci_controller *controller = descriptor->context;
    struct pci_location at = location_of(descriptor);
    uint16_t wanted = PCI_COMMAND_MASTER | PCI_COMMAND_MEMORY;
    config_write(controller, at, PCI_COMMAND, 2,
                 read16(controller, at, PCI_COMMAND) | wanted);
    return (read16(controller, at, PCI_COMMAND) & wanted) == wanted;
}

static int pci_config(const struct device_descriptor *descriptor,
                      uint32_t offset, uint32_t width, uint32_t *value) {
    if ((width != 1 && width != 2 && width != 4) || offset >= PCI_CONFIG_SIZE ||
        offset % width != 0)
        return AETHER_INVALID;
    return config_read(descriptor->context, location_of(descriptor),
                       (uint16_t)offset, (uint8_t)width, value)
               ? AETHER_OK
               : AETHER_NOT_FOUND;
}

/* BARs, bridge windows and the ROM are the kernel's: it placed them. */
static bool pci_register_owned(struct pci_controller *controller,
                               struct pci_location at, uint32_t offset,
                               uint32_t width) {
    bool bridge = (read8(controller, at, PCI_HEADER_TYPE) &
                   (uint8_t)~PCI_HEADER_MULTIFUNCTION) == PCI_HEADER_BRIDGE;
    uint32_t owned_end = bridge ? PCI_CAPABILITIES : PCI_SUBSYSTEM - 4U;
    uint32_t rom = bridge ? 0x38U : 0x30U;
    uint32_t end = offset + width;
    return (offset < owned_end && end > PCI_BAR_FIRST) ||
           (offset < rom + 4U && end > rom);
}

static int pci_config_store(const struct device_descriptor *descriptor,
                            uint32_t offset, uint32_t width, uint32_t value) {
    if ((width != 1 && width != 2 && width != 4) || offset >= PCI_CONFIG_SIZE ||
        offset % width != 0 ||
        (width < 4 && value >= (UINT32_C(1) << (width * 8))))
        return AETHER_INVALID;
    struct pci_controller *controller = descriptor->context;
    struct pci_location at = location_of(descriptor);
    if (pci_register_owned(controller, at, offset, width))
        return AETHER_DENIED;
    if (at.bus < controller->bus_first || at.bus > controller->bus_last)
        return AETHER_NOT_FOUND;
    return controller->ops->write(controller, at.bus, at.slot, at.function,
                                  (uint16_t)offset, (uint8_t)width, value)
               ? AETHER_OK
               : AETHER_NOT_FOUND;
}

static const struct device_ops pci_ops = {.present = pci_present,
                                          .quiesce = pci_quiesce,
                                          .resume = pci_resume,
                                          .config_read = pci_config,
                                          .config_write = pci_config_store};

static const struct device_ops pci_function_ops = {.present = pci_present,
                                                   .config_read = pci_config};

/* No IOMMU: a device sees physical addresses, coherently with the caches. */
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

const struct device_dma_ops pci_direct_dma_ops = {.coherent = true,
                                                  .map = direct_dma_map,
                                                  .unmap = direct_dma_unmap,
                                                  .sync = direct_dma_sync};

/* What one pass over a host carries with it. */
struct pci_scan {
    const struct boot_info *boot;
    struct pci_controller *controller;
    /* Assignment only: the bus-side cursor and end of the memory window. */
    uint64_t next;
    uint64_t end;
    uint8_t next_bus;
};

/* A window overlapping RAM was never assigned or was read wrong; publishing
 * it would let a driver write over memory. */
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

static bool window_is_memory(const struct boot_pci_window *window) {
    uint32_t space = window->flags & BOOT_PCI_WINDOW_SPACE;
    return space == BOOT_PCI_WINDOW_MEMORY32 ||
           space == BOOT_PCI_WINDOW_MEMORY64;
}

/* Where the processor reaches a bus address. Without windows, or for an
 * address firmware put outside them, the two are taken to be the same. */
static uint64_t bus_to_cpu(const struct pci_controller *controller,
                           uint64_t address, uint64_t size) {
    for (size_t index = 0; index < controller->window_count; ++index) {
        const struct boot_pci_window *window = &controller->windows[index];
        if (window_is_memory(window) && address >= window->pci &&
            range_valid(address - window->pci, size, window->size))
            return window->cpu + (address - window->pci);
    }
    return address;
}

struct pci_bar {
    uint64_t address;
    uint64_t size;
    bool wide;
    bool memory;
};

/* A BAR's size is found by writing all ones and seeing which bits stick. */
static void bar_probe(struct pci_controller *controller, struct pci_location at,
                      uint16_t offset, struct pci_bar *bar) {
    *bar = (struct pci_bar){0};
    uint32_t low = read32(controller, at, offset);
    if ((low & PCI_BAR_SPACE_IO) != 0)
        return;
    bar->wide = (low & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64;
    uint32_t high = bar->wide ? read32(controller, at, offset + 4) : 0;
    uint16_t command = read16(controller, at, PCI_COMMAND);
    config_write(
        controller, at, PCI_COMMAND, 2,
        command & ~(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER | PCI_COMMAND_IO));
    config_write(controller, at, offset, 4, UINT32_MAX);
    if (bar->wide)
        config_write(controller, at, offset + 4, 4, UINT32_MAX);
    uint32_t sized_low = read32(controller, at, offset);
    uint32_t sized_high = bar->wide ? read32(controller, at, offset + 4) : 0;
    config_write(controller, at, offset, 4, low);
    if (bar->wide)
        config_write(controller, at, offset + 4, 4, high);
    config_write(controller, at, PCI_COMMAND, 2, command);
    uint64_t mask = (uint64_t)(sized_low & PCI_BAR_ADDRESS_MASK);
    /* No writable address bits means no window. */
    if (bar->wide ? (mask | sized_high) == 0 : mask == 0)
        return;
    mask |=
        bar->wide ? (uint64_t)sized_high << 32 : UINT64_C(0xffffffff00000000);
    bar->memory = true;
    bar->size = ~mask + 1;
    bar->address = (uint64_t)(low & PCI_BAR_ADDRESS_MASK) |
                   (bar->wide ? (uint64_t)high << 32 : 0);
}

/* Place a BAR in the window, at least page-aligned so no two share a page. */
static bool bar_assign(struct pci_scan *scan, struct pci_location at,
                       uint16_t offset, struct pci_bar *bar) {
    uint64_t alignment = MAX(bar->size, (uint64_t)PAGE_SIZE);
    uint64_t base = ALIGN_UP(scan->next, alignment);
    if (base < scan->next || base > scan->end || scan->end - base < bar->size ||
        (!bar->wide && base + bar->size - 1 > UINT32_MAX)) {
        log_printf(LOG_WARN, "pci %u:%u.%u bar at %x of size %llx does not fit",
                   at.bus, at.slot, at.function, offset,
                   (unsigned long long)bar->size);
        return false;
    }
    scan->next = base + MAX(bar->size, (uint64_t)PAGE_SIZE);
    config_write(scan->controller, at, offset, 4, (uint32_t)base);
    if (bar->wide)
        config_write(scan->controller, at, offset + 4, 4,
                     (uint32_t)(base >> 32));
    bar->address = base;
    return true;
}

static int publish_bar(struct pci_scan *scan, struct pci_location at,
                       size_t index, const struct pci_bar *bar,
                       uint32_t identity, uint32_t subsystem) {
    uint64_t address = bus_to_cpu(scan->controller, bar->address, bar->size);
    /* Page tables reach DEVICE_LIMIT, not the smaller memory window. */
    if (!range_valid(address, bar->size, DEVICE_LIMIT)) {
        log_printf(LOG_WARN,
                   "pci bus %u slot %u function %u bar %u address %llx "
                   "size %llx is out of reach",
                   at.bus, at.slot, at.function, (unsigned int)index,
                   (unsigned long long)address, (unsigned long long)bar->size);
        return AETHER_OK;
    }
    if (!window_is_hardware(scan->boot, address, bar->size))
        return AETHER_OK;
    const struct device_descriptor descriptor = {
        .info = {.address = address,
                 .size = bar->size,
                 .kind = AETHER_DEVICE_PCI_BAR,
                 .resource = AETHER_DEVICE_RESOURCE_MMIO,
                 .pci_segment = scan->controller->segment,
                 .pci_bus = at.bus,
                 .pci_slot = at.slot,
                 .pci_function = at.function,
                 .pci_bar = (uint8_t)index,
                 .pci_vendor = (uint16_t)identity,
                 .pci_device = (uint16_t)(identity >> 16),
                 .pci_subsystem_vendor = (uint16_t)(subsystem & 0xffffU),
                 .pci_subsystem_device = (uint16_t)(subsystem >> 16)},
        .ops = &pci_ops,
        .context = scan->controller,
        .dma_domain = scan->controller->domain,
        .protections = AETHER_PROT_READ | AETHER_PROT_WRITE};
    return device_register(&descriptor);
}

/* Configuration belongs to the function, including devices without MMIO. */
static int publish_function(struct pci_scan *scan, struct pci_location at,
                            uint32_t identity, uint32_t subsystem,
                            uint32_t kind) {
    const struct device_descriptor descriptor = {
        .info = {.size = PCI_CONFIG_SIZE,
                 .kind = kind,
                 .resource = AETHER_DEVICE_RESOURCE_PCI_FUNCTION_CONFIG,
                 .pci_segment = scan->controller->segment,
                 .pci_bus = at.bus,
                 .pci_slot = at.slot,
                 .pci_function = at.function,
                 .pci_vendor = (uint16_t)identity,
                 .pci_device = (uint16_t)(identity >> 16),
                 .pci_subsystem_vendor = (uint16_t)subsystem,
                 .pci_subsystem_device = (uint16_t)(subsystem >> 16)},
        .ops = &pci_function_ops,
        .context = scan->controller,
        .protections = AETHER_PROT_READ};
    return device_register(&descriptor);
}

/* Size every BAR of an endpoint, place it when assigning, then publish. */
static int endpoint(struct pci_scan *scan, struct pci_location at,
                    uint32_t identity) {
    struct pci_controller *controller = scan->controller;
    struct pci_bar bars[PCI_BAR_COUNT] = {0};
    bool placed = false;
    for (size_t index = 0; index < PCI_BAR_COUNT;) {
        uint16_t offset = (uint16_t)(PCI_BAR_FIRST + index * 4);
        struct pci_bar *bar = &bars[index];
        bar_probe(controller, at, offset, bar);
        size_t step = bar->wide ? 2 : 1;
        if (bar->memory && controller->assign) {
            if (bar_assign(scan, at, offset, bar))
                placed = true;
            else
                bar->memory = false;
        }
        /* Firmware leaves windows it never assigned at zero. */
        if (!controller->assign && bar->address == 0)
            bar->memory = false;
        index += step;
    }
    if (placed)
        config_write(controller, at, PCI_COMMAND, 2,
                     read16(controller, at, PCI_COMMAND) | PCI_COMMAND_MEMORY |
                         PCI_COMMAND_MASTER);
    if (controller->ops->found != NULL)
        controller->ops->found(controller, at.bus, at.slot, at.function,
                               identity);
    uint32_t subsystem = read32(controller, at, PCI_SUBSYSTEM);
    for (size_t index = 0; index < PCI_BAR_COUNT; ++index) {
        if (!bars[index].memory)
            continue;
        int result =
            publish_bar(scan, at, index, &bars[index], identity, subsystem);
        if (result != AETHER_OK)
            return result;
    }
    return publish_function(scan, at, identity, subsystem,
                            AETHER_DEVICE_PCI_FUNCTION);
}

/* Below a PCIe root or downstream port there is only ever device 0. */
static bool single_child(struct pci_controller *controller,
                         struct pci_location at) {
    if ((read16(controller, at, PCI_STATUS) & PCI_STATUS_CAPABILITIES) == 0)
        return false;
    uint8_t offset = read8(controller, at, PCI_CAPABILITIES) & 0xfcU;
    for (unsigned int steps = 0; offset != 0 && steps < PCI_CAP_LIST_LIMIT;
         ++steps) {
        if (read8(controller, at, offset) == PCI_CAP_EXPRESS) {
            unsigned int type = (read16(controller, at, offset + 2) >> 4) & 15U;
            return type == PCI_EXPRESS_ROOT_PORT ||
                   type == PCI_EXPRESS_DOWNSTREAM;
        }
        offset = read8(controller, at, offset + 1) & 0xfcU;
    }
    return false;
}

static int assign_bus(struct pci_scan *scan, uint8_t bus, bool only_one);

/* Number the bridge's buses, enumerate them, then open a memory window just
 * wide enough for what was placed behind it. I/O and prefetch stay shut. */
static int bridge(struct pci_scan *scan, struct pci_location at) {
    struct pci_controller *controller = scan->controller;
    if (scan->next_bus >= controller->bus_last) {
        log_printf(LOG_WARN, "pci %u:%u.%u: no bus number left for bridge",
                   at.bus, at.slot, at.function);
        return AETHER_OK;
    }
    uint8_t secondary = ++scan->next_bus;
    uint32_t numbers = read32(controller, at, PCI_BUS_NUMBERS) & 0xff000000U;
    config_write(controller, at, PCI_BUS_NUMBERS, 4,
                 numbers | at.bus | (uint32_t)secondary << 8 |
                     (uint32_t)controller->bus_last << 16);
    config_write(controller, at, PCI_IO_BASE, 2, 0x00f0U);
    config_write(controller, at, PCI_PREFETCH_BASE, 4, 0x0000fff0U);
    config_write(controller, at, PCI_PREFETCH_BASE_UPPER, 4, 0);
    config_write(controller, at, PCI_PREFETCH_LIMIT_UPPER, 4, 0);
    scan->next = ALIGN_UP(scan->next, PCI_BRIDGE_ALIGNMENT);
    uint64_t base = scan->next;
    int result = assign_bus(scan, secondary, single_child(controller, at));
    config_write(controller, at, PCI_BUS_NUMBERS, 4,
                 numbers | at.bus | (uint32_t)secondary << 8 |
                     (uint32_t)scan->next_bus << 16);
    scan->next = ALIGN_UP(scan->next, PCI_BRIDGE_ALIGNMENT);
    if (scan->next > base && scan->next - 1 <= UINT32_MAX)
        config_write(controller, at, PCI_MEMORY_BASE, 4,
                     (uint32_t)((base >> 16) & 0xfff0U) |
                         (uint32_t)(((scan->next - 1) >> 16) & 0xfff0U) << 16);
    else
        config_write(controller, at, PCI_MEMORY_BASE, 4, 0x0000fff0U);
    config_write(controller, at, PCI_COMMAND, 2,
                 read16(controller, at, PCI_COMMAND) | PCI_COMMAND_MEMORY |
                     PCI_COMMAND_MASTER);
    return result;
}

static int assign_bus(struct pci_scan *scan, uint8_t bus, bool only_one) {
    struct pci_controller *controller = scan->controller;
    for (uint8_t slot = 0; slot < (only_one ? 1 : 32); ++slot) {
        for (uint8_t function = 0; function < 8; ++function) {
            struct pci_location at = {bus, slot, function};
            uint32_t identity = read32(controller, at, PCI_VENDOR);
            if ((uint16_t)identity == PCI_VENDOR_NONE ||
                (uint16_t)identity == 0) {
                if (function == 0)
                    break;
                continue;
            }
            uint8_t header = read8(controller, at, PCI_HEADER_TYPE);
            int result = AETHER_OK;
            if ((header & 0x7fU) == PCI_HEADER_BRIDGE) {
                result = publish_function(scan, at, identity, 0,
                                          AETHER_DEVICE_PCI_BRIDGE);
                if (result == AETHER_OK)
                    result = bridge(scan, at);
            } else if ((header & 0x7fU) == 0) {
                result = endpoint(scan, at, identity);
            } else {
                result = publish_function(scan, at, identity, 0,
                                          AETHER_DEVICE_PCI_FUNCTION);
            }
            if (result != AETHER_OK)
                return result;
            if (function == 0 && (header & PCI_HEADER_MULTIFUNCTION) == 0)
                break;
        }
    }
    return AETHER_OK;
}

/* Firmware configured the bridges: walk every bus and publish endpoints. */
static int probe_bus(struct pci_scan *scan, uint8_t bus) {
    struct pci_controller *controller = scan->controller;
    for (uint8_t slot = 0; slot < 32; ++slot) {
        for (uint8_t function = 0; function < 8; ++function) {
            struct pci_location at = {bus, slot, function};
            uint32_t identity = read32(controller, at, PCI_VENDOR);
            if ((uint16_t)identity == PCI_VENDOR_NONE ||
                (uint16_t)identity == 0)
                continue;
            uint8_t header = read8(controller, at, PCI_HEADER_TYPE);
            uint32_t kind = (header & 0x7fU) == PCI_HEADER_BRIDGE
                                ? AETHER_DEVICE_PCI_BRIDGE
                                : AETHER_DEVICE_PCI_FUNCTION;
            int result = (header & 0x7fU) == 0
                             ? endpoint(scan, at, identity)
                             : publish_function(scan, at, identity, 0, kind);
            if (result != AETHER_OK)
                return result;
            if (function == 0 && (header & PCI_HEADER_MULTIFUNCTION) == 0)
                break;
        }
    }
    return AETHER_OK;
}

/* The memory window BARs are placed in: non-prefetchable 32-bit first. */
static const struct boot_pci_window *
memory_window(const struct pci_controller *controller) {
    const struct boot_pci_window *chosen = NULL;
    for (size_t index = 0; index < controller->window_count; ++index) {
        const struct boot_pci_window *window = &controller->windows[index];
        if (!window_is_memory(window))
            continue;
        if (chosen == NULL || ((window->flags & BOOT_PCI_WINDOW_SPACE) ==
                                   BOOT_PCI_WINDOW_MEMORY32 &&
                               (window->flags & BOOT_PCI_WINDOW_PREFETCH) == 0))
            chosen = window;
    }
    return chosen;
}

int pci_controller_register(const struct boot_info *boot,
                            const struct pci_controller *controller) {
    if (boot == NULL || controller == NULL || controller->ops == NULL ||
        controller->ops->read == NULL || controller->ops->write == NULL ||
        controller->bus_last < controller->bus_first)
        return AETHER_INVALID;
    if (controller_count == PCI_HOST_LIMIT)
        return AETHER_LIMIT;
    struct pci_controller *stored = &controllers[controller_count++];
    *stored = *controller;
    struct pci_scan scan = {
        .boot = boot, .controller = stored, .next_bus = stored->bus_first};
    if (!stored->assign) {
        for (uint8_t bus = stored->bus_first;; ++bus) {
            int result = probe_bus(&scan, bus);
            if (result != AETHER_OK || bus == stored->bus_last)
                return result;
        }
    }
    const struct boot_pci_window *window = memory_window(stored);
    if (window == NULL)
        return AETHER_NOT_FOUND;
    scan.next = window->pci;
    scan.end = window->pci + window->size;
    return assign_bus(&scan, stored->bus_first, false);
}

int pci_host_register(const struct boot_info *boot,
                      const struct boot_device *device,
                      struct device_dma_domain **domain) {
    /* SoC-specific hosts are brought up by the architecture that has them. */
    if (device->pci_controller != BOOT_PCI_ECAM)
        return AETHER_NOT_SUPPORTED;
    return pci_ecam_register(boot, device, domain);
}
