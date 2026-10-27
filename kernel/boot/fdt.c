#include <kernel/fdt.h>

#define FDT_MAGIC UINT32_C(0xd00dfeed)
#define FDT_BEGIN_NODE 1
#define FDT_END_NODE 2
#define FDT_PROPERTY 3
#define FDT_NOP 4
#define FDT_END 9

struct scan_node {
    uint32_t address_cells;
    uint32_t size_cells;
    uint32_t parent_address_cells;
    uint32_t parent_size_cells;
    const uint8_t *reg;
    uint32_t reg_size;
    const uint8_t *compatible;
    uint32_t compatible_size;
    const uint8_t *interrupts;
    uint32_t interrupts_size;
    const uint8_t *ranges;
    uint32_t ranges_size;
    const uint8_t *dma_ranges;
    uint32_t dma_ranges_size;
    bool has_ranges;
    bool pci_ssc;
    uint8_t pci_max_speed;
    bool memory;
    bool cpu;
    bool disabled;
    bool reserved_bus;
    bool reserved;
    bool use_hvc;
    bool chosen;
    bool cpu_bus;
    bool bus_range;
    uint8_t bus_first;
    uint8_t bus_last;
    uint16_t domain;
    uint8_t register_shift;
    uint8_t register_width;
};

uint32_t fdt_read_u32(const void *pointer) {
    const uint8_t *bytes = pointer;
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

uint64_t fdt_read_u64(const void *pointer) {
    const uint8_t *bytes = pointer;
    return (uint64_t)fdt_read_u32(bytes) << 32 | fdt_read_u32(bytes + 4);
}

static bool bounded_string(const uint8_t *value, uint32_t size) {
    return size != 0 && value[size - 1] == 0;
}

static bool property_is(const uint8_t *value, uint32_t size,
                        const char *expected) {
    size_t length = strlen(expected) + 1;
    return size == length && memcmp(value, expected, length) == 0;
}

static bool compatible(const struct scan_node *node, const char *name) {
    uint32_t offset = 0;
    while (offset < node->compatible_size) {
        const char *item = (const char *)node->compatible + offset;
        size_t remaining = node->compatible_size - offset;
        size_t length = strnlen(item, remaining);
        if (length == remaining)
            return false;
        if (strcmp(item, name) == 0)
            return true;
        offset += (uint32_t)length + 1;
    }
    return false;
}

int fdt_open(struct fdt *tree, const void *blob, size_t available) {
    if (tree == NULL || blob == NULL || available < 40)
        return FDT_TRUNCATED;
    const uint8_t *bytes = blob;
    if (fdt_read_u32(bytes) != FDT_MAGIC)
        return FDT_INVALID;
    uint32_t total = fdt_read_u32(bytes + 4);
    if (total < 40 || total > available)
        return FDT_TRUNCATED;
    if (fdt_read_u32(bytes + 20) < 17 || fdt_read_u32(bytes + 24) > 17)
        return FDT_UNSUPPORTED;
    *tree = (struct fdt){.blob = bytes,
                         .size = total,
                         .structure = fdt_read_u32(bytes + 8),
                         .strings = fdt_read_u32(bytes + 12),
                         .reservations = fdt_read_u32(bytes + 16),
                         .strings_size = fdt_read_u32(bytes + 32),
                         .structure_size = fdt_read_u32(bytes + 36)};
    if ((tree->structure & 3) != 0 || (tree->reservations & 7) != 0 ||
        tree->structure < 40 || tree->strings < 40 || tree->reservations < 40 ||
        !range_valid(tree->structure, tree->structure_size, total) ||
        !range_valid(tree->strings, tree->strings_size, total) ||
        !range_valid(tree->reservations, 16, total))
        return FDT_INVALID;
    uint64_t structure_end = (uint64_t)tree->structure + tree->structure_size;
    uint64_t strings_end = (uint64_t)tree->strings + tree->strings_size;
    if (tree->structure < strings_end && tree->strings < structure_end)
        return FDT_INVALID;
    return FDT_OK;
}

static int add_region(struct boot_region *regions, size_t *count, uint64_t base,
                      uint64_t size) {
    if (size == 0)
        return FDT_OK;
    if (base > UINT64_MAX - size)
        return FDT_INVALID;
    if (*count >= BOOT_MAX_REGIONS)
        return FDT_CAPACITY;
    regions[(*count)++] = (struct boot_region){base, size};
    return FDT_OK;
}

static int cells_read(const uint8_t *value, uint32_t cells, uint64_t *output) {
    if (cells > 2)
        return FDT_UNSUPPORTED;
    *output = 0;
    for (uint32_t index = 0; index < cells; ++index)
        *output = (*output << 32) | fdt_read_u32(value + index * 4);
    return FDT_OK;
}

static int translate(const struct scan_node *nodes, size_t depth,
                     uint64_t *address, uint64_t size) {
    while (depth > 2) {
        const struct scan_node *bus = &nodes[depth - 2];
        if (!bus->has_ranges)
            return FDT_UNSUPPORTED;
        if (bus->ranges_size != 0) {
            uint32_t cells = bus->address_cells + bus->parent_address_cells +
                             bus->size_cells;
            if (cells == 0 || bus->ranges_size % (cells * 4) != 0)
                return FDT_INVALID;
            bool found = false;
            for (uint32_t offset = 0; offset < bus->ranges_size;
                 offset += cells * 4) {
                const uint8_t *entry = bus->ranges + offset;
                uint64_t child, parent, length;
                if (cells_read(entry, bus->address_cells, &child) != 0 ||
                    cells_read(entry + bus->address_cells * 4,
                               bus->parent_address_cells, &parent) != 0 ||
                    cells_read(entry + (bus->address_cells +
                                        bus->parent_address_cells) *
                                           4,
                               bus->size_cells, &length) != 0)
                    return FDT_UNSUPPORTED;
                if (*address >= child &&
                    range_valid(*address - child, size, length)) {
                    uint64_t delta = *address - child;
                    if (parent > UINT64_MAX - delta ||
                        size > UINT64_MAX - parent - delta)
                        return FDT_INVALID;
                    *address = parent + delta;
                    found = true;
                    break;
                }
            }
            if (!found)
                return FDT_INVALID;
        }
        --depth;
    }
    return FDT_OK;
}

/* A PCI node's `ranges` or `dma-ranges`: a three-cell bus address, a parent
 * address, and a size. Outbound parent addresses go through the buses above. */
static int pci_windows(const struct scan_node *nodes, size_t depth,
                       const uint8_t *value, uint32_t size, bool outbound,
                       struct boot_pci_window *windows, size_t *count) {
    const struct scan_node *node = &nodes[depth - 1];
    uint32_t cells =
        node->address_cells + node->parent_address_cells + node->size_cells;
    if (node->address_cells != 3 || node->size_cells == 0 ||
        size % (cells * 4) != 0)
        return FDT_INVALID;
    for (uint32_t offset = 0; offset < size; offset += cells * 4) {
        const uint8_t *entry = value + offset;
        struct boot_pci_window window = {.flags = fdt_read_u32(entry)};
        if (cells_read(entry + 4, 2, &window.pci) != 0 ||
            cells_read(entry + 12, node->parent_address_cells, &window.cpu) !=
                0 ||
            cells_read(entry + 12 + node->parent_address_cells * 4,
                       node->size_cells, &window.size) != 0)
            return FDT_UNSUPPORTED;
        if (window.size == 0 || window.pci > UINT64_MAX - window.size ||
            window.cpu > UINT64_MAX - window.size)
            return FDT_INVALID;
        if (outbound) {
            int result = translate(nodes, depth, &window.cpu, window.size);
            if (result != 0)
                return result;
        }
        /* Hosts name a handful; any past the table are left unused. */
        if (*count < BOOT_MAX_PCI_WINDOWS)
            windows[(*count)++] = window;
    }
    return FDT_OK;
}

static int finish_node(const struct fdt *tree, const struct scan_node *nodes,
                       size_t depth, struct boot_info *info) {
    const struct scan_node *node = &nodes[depth - 1];
    if (node->disabled)
        return FDT_OK;
    if (node->cpu) {
        if (info->cpu_count == BOOT_MAX_CPUS)
            return FDT_CAPACITY;
        uint64_t identifier;
        if (node->parent_address_cells == 0 || node->parent_address_cells > 2 ||
            node->reg_size != node->parent_address_cells * 4 ||
            cells_read(node->reg, node->parent_address_cells, &identifier) !=
                FDT_OK)
            return FDT_INVALID;
        for (size_t index = 0; index < info->cpu_count; ++index) {
            if (info->cpu_ids[index] == identifier)
                return FDT_INVALID;
        }
        info->cpu_ids[info->cpu_count++] = identifier;
    }
    struct boot_device device = {0};
    bool is_device = true;
    if (compatible(node, "arm,pl011")) {
        /* The ACPI SPCR interface type, so both sources read the same. */
        device.kind = BOOT_DEVICE_SERIAL;
        device.identifier = 3;
    } else if (compatible(node, "ns16550a") ||
               compatible(node, "snps,dw-apb-uart"))
        device.kind = BOOT_DEVICE_SERIAL;
    else if (compatible(node, "arm,gic-v3")) {
        device.kind = BOOT_DEVICE_INTERRUPT_CONTROLLER;
        device.identifier = 3;
    } else if (compatible(node, "arm,cortex-a15-gic") ||
               compatible(node, "arm,gic-400")) {
        device.kind = BOOT_DEVICE_INTERRUPT_CONTROLLER;
        device.identifier = 2;
    } else if (tree->pci_hosts && compatible(node, "pci-host-ecam-generic"))
        device.kind = BOOT_DEVICE_PCI_HOST;
    else if (tree->pci_hosts && compatible(node, "brcm,bcm2711-pcie")) {
        device.kind = BOOT_DEVICE_PCI_HOST;
        device.pci_controller = BOOT_PCI_BRCMSTB;
    } else if (compatible(node, "brcm,bcm2835-mbox"))
        device.kind = BOOT_DEVICE_FIRMWARE_MAILBOX;
    else if (compatible(node, "arm,pl031") ||
             compatible(node, "google,goldfish-rtc"))
        device.kind = BOOT_DEVICE_RTC;
    else if (compatible(node, "arm,armv8-timer"))
        device.kind = BOOT_DEVICE_TIMER;
    else if (compatible(node, "virtio,mmio"))
        device.kind = BOOT_DEVICE_VIRTIO_MMIO;
    else if (compatible(node, "arm,psci-0.2") ||
             compatible(node, "arm,psci-1.0"))
        device.kind = BOOT_DEVICE_POWER;
    else
        is_device = false;
    if (!node->memory && !node->reserved && !is_device)
        return FDT_OK;
    uint32_t cells = node->parent_address_cells + node->parent_size_cells;
    if (node->reg_size != 0 &&
        (cells == 0 || node->reg_size % (cells * 4) != 0))
        return FDT_INVALID;
    for (uint32_t offset = 0; offset < node->reg_size; offset += cells * 4) {
        uint64_t address, size;
        if (cells_read(node->reg + offset, node->parent_address_cells,
                       &address) != 0 ||
            cells_read(node->reg + offset + node->parent_address_cells * 4,
                       node->parent_size_cells, &size) != 0)
            return FDT_UNSUPPORTED;
        int result = translate(nodes, depth, &address, size);
        if (result != 0)
            return result;
        if (node->memory)
            result =
                add_region(info->memory, &info->memory_count, address, size);
        else if (node->reserved)
            result = add_region(info->reserved, &info->reserved_count, address,
                                size);
        else {
            if (device.resource_count == ARRAY_SIZE(device.resources))
                return FDT_CAPACITY;
            if (size > UINT64_MAX - address)
                return FDT_INVALID;
            device.resources[device.resource_count++] = (struct boot_resource){
                .type = BOOT_RESOURCE_MMIO, .base = address, .size = size};
        }
        if (result != 0)
            return result;
    }
    if (is_device) {
        device.register_shift = node->register_shift;
        device.register_width =
            node->register_width != 0 ? node->register_width : 1;
        if (node->interrupts_size % 4 != 0)
            return FDT_CAPACITY;
        size_t interrupt_cells = node->interrupts_size / 4;
        size_t stride = interrupt_cells % 3 == 0 ? 3 : 1;
        size_t count = interrupt_cells / stride;
        if (count > ARRAY_SIZE(device.interrupts))
            return FDT_CAPACITY;
        for (size_t index = 0; index < count; ++index) {
            const uint8_t *entry = node->interrupts + index * stride * 4;
            device.interrupts[index] = (struct boot_interrupt){
                .number = fdt_read_u32(entry + (stride == 3 ? 4 : 0)),
                .flags = stride == 3 ? fdt_read_u32(entry + 8) : 0,
                .type = stride == 3 ? fdt_read_u32(entry) : 0};
        }
        device.interrupt_count = count;
        if (node->use_hvc)
            device.flags |= BOOT_DEVICE_POWER_HVC;
        if (device.kind == BOOT_DEVICE_PCI_HOST) {
            if (device.resource_count != 1)
                return FDT_INVALID;
            int result =
                pci_windows(nodes, depth, node->ranges, node->ranges_size, true,
                            device.pci_outbound, &device.pci_outbound_count);
            if (result == FDT_OK)
                result = pci_windows(
                    nodes, depth, node->dma_ranges, node->dma_ranges_size,
                    false, device.pci_inbound, &device.pci_inbound_count);
            if (result != FDT_OK)
                return result;
            device.pci_max_speed = node->pci_max_speed;
            if (node->pci_ssc)
                device.flags |= BOOT_DEVICE_PCI_SSC;
            /* Config space is not memory-mapped by bus here. */
            uint64_t buses = device.pci_controller == BOOT_PCI_BRCMSTB
                                 ? 256
                                 : device.resources[0].size >> 20;
            device.pci_segment = node->domain;
            device.pci_bus = node->bus_range ? node->bus_first : 0;
            device.pci_bus_end = node->bus_range
                                     ? node->bus_last
                                     : (uint8_t)(MIN(buses, UINT64_C(256)) - 1);
            if (buses == 0 || device.pci_bus_end < device.pci_bus)
                return FDT_INVALID;
            /* The window starts at the first bus of the range. */
            device.identifier = device.pci_bus;
        }
        if (info->device_count == BOOT_MAX_DEVICES)
            return FDT_CAPACITY;
        info->devices[info->device_count++] = device;
    }
    return FDT_OK;
}

static int set_property(struct scan_node *node, const char *name,
                        const uint8_t *value, uint32_t size) {
    if (strcmp(name, "#address-cells") == 0 ||
        strcmp(name, "#size-cells") == 0) {
        if (size != 4)
            return FDT_INVALID;
        uint32_t cells = fdt_read_u32(value);
        if (cells > 4)
            return FDT_UNSUPPORTED;
        if (strcmp(name, "#address-cells") == 0)
            node->address_cells = cells;
        else
            node->size_cells = cells;
    } else if (strcmp(name, "reg") == 0) {
        node->reg = value;
        node->reg_size = size;
    } else if (strcmp(name, "compatible") == 0) {
        if (!bounded_string(value, size))
            return FDT_INVALID;
        node->compatible = value;
        node->compatible_size = size;
    } else if (strcmp(name, "device_type") == 0) {
        if (!bounded_string(value, size))
            return FDT_INVALID;
        node->memory = property_is(value, size, "memory");
        node->cpu = property_is(value, size, "cpu");
    } else if (strcmp(name, "status") == 0) {
        if (!bounded_string(value, size))
            return FDT_INVALID;
        node->disabled |= !property_is(value, size, "okay") &&
                          !property_is(value, size, "ok");
    } else if (strcmp(name, "interrupts") == 0) {
        node->interrupts = value;
        node->interrupts_size = size;
    } else if (strcmp(name, "ranges") == 0) {
        node->has_ranges = true;
        node->ranges = value;
        node->ranges_size = size;
    } else if (strcmp(name, "dma-ranges") == 0) {
        node->dma_ranges = value;
        node->dma_ranges_size = size;
    } else if (strcmp(name, "brcm,enable-ssc") == 0) {
        node->pci_ssc = true;
    } else if (strcmp(name, "max-link-speed") == 0) {
        if (size != 4 || fdt_read_u32(value) > 255)
            return FDT_INVALID;
        node->pci_max_speed = (uint8_t)fdt_read_u32(value);
    } else if (strcmp(name, "method") == 0) {
        node->use_hvc = property_is(value, size, "hvc");
    } else if (strcmp(name, "bus-range") == 0) {
        if (size != 8 || fdt_read_u32(value) > 255 ||
            fdt_read_u32(value + 4) > 255)
            return FDT_INVALID;
        node->bus_range = true;
        node->bus_first = (uint8_t)fdt_read_u32(value);
        node->bus_last = (uint8_t)fdt_read_u32(value + 4);
    } else if (strcmp(name, "linux,pci-domain") == 0) {
        if (size != 4 || fdt_read_u32(value) > UINT16_MAX)
            return FDT_INVALID;
        node->domain = (uint16_t)fdt_read_u32(value);
    } else if (strcmp(name, "reg-shift") == 0) {
        if (size != 4 || fdt_read_u32(value) > 4)
            return FDT_UNSUPPORTED;
        node->register_shift = (uint8_t)fdt_read_u32(value);
    } else if (strcmp(name, "reg-io-width") == 0) {
        if (size != 4 || (fdt_read_u32(value) != 1 && fdt_read_u32(value) != 4))
            return FDT_UNSUPPORTED;
        node->register_width = (uint8_t)fdt_read_u32(value);
    }
    return FDT_OK;
}

int fdt_scan(const struct fdt *tree, struct boot_info *info) {
    if (tree == NULL || info == NULL)
        return FDT_INVALID;
    memset(info, 0, sizeof(*info));
    info->firmware = (struct boot_blob){
        .source = BOOT_FIRMWARE_DTB, .data = tree->blob, .size = tree->size};
    uint32_t reservation = tree->reservations;
    for (;;) {
        if (!range_valid(reservation, 16, tree->size))
            return FDT_TRUNCATED;
        if ((reservation < tree->structure + tree->structure_size &&
             reservation + 16 > tree->structure) ||
            (reservation < tree->strings + tree->strings_size &&
             reservation + 16 > tree->strings))
            return FDT_INVALID;
        uint64_t base = fdt_read_u64(tree->blob + reservation);
        uint64_t size = fdt_read_u64(tree->blob + reservation + 8);
        reservation += 16;
        if (base == 0 && size == 0)
            break;
        int result =
            add_region(info->reserved, &info->reserved_count, base, size);
        if (result != 0)
            return result;
    }
    struct scan_node nodes[FDT_MAX_DEPTH];
    size_t depth = 0;
    bool saw_root = false;
    bool initrd_start_seen = false;
    bool initrd_end_seen = false;
    bool bootargs_seen = false;
    uint64_t initrd_end = 0;
    uint32_t offset = 0;
    const uint8_t *structure = tree->blob + tree->structure;
    while (range_valid(offset, 4, tree->structure_size)) {
        uint32_t token = fdt_read_u32(structure + offset);
        offset += 4;
        if (token == FDT_BEGIN_NODE) {
            if (depth == FDT_MAX_DEPTH || (depth == 0 && saw_root))
                return FDT_CAPACITY;
            const char *name = (const char *)structure + offset;
            size_t length = strnlen(name, tree->structure_size - offset);
            if (length == tree->structure_size - offset)
                return FDT_TRUNCATED;
            uint64_t next = ((uint64_t)offset + length + 4) & ~UINT64_C(3);
            if (next > tree->structure_size)
                return FDT_TRUNCATED;
            offset = (uint32_t)next;
            struct scan_node *node = &nodes[depth];
            memset(node, 0, sizeof(*node));
            node->address_cells = 2;
            node->size_cells = 1;
            if (depth != 0) {
                const struct scan_node *parent = &nodes[depth - 1];
                node->parent_address_cells = parent->address_cells;
                node->parent_size_cells = parent->size_cells;
                node->disabled = parent->disabled;
                node->reserved = parent->reserved_bus;
            } else if (length != 0) {
                return FDT_INVALID;
            }
            node->reserved_bus =
                depth == 1 && strcmp(name, "reserved-memory") == 0;
            node->chosen = depth == 1 && strcmp(name, "chosen") == 0;
            node->cpu_bus = depth == 1 && strcmp(name, "cpus") == 0;
            saw_root = true;
            ++depth;
        } else if (token == FDT_END_NODE) {
            if (depth == 0)
                return FDT_INVALID;
            int result = finish_node(tree, nodes, depth, info);
            if (result != 0)
                return result;
            --depth;
        } else if (token == FDT_PROPERTY) {
            if (depth == 0 || !range_valid(offset, 8, tree->structure_size))
                return FDT_TRUNCATED;
            uint32_t size = fdt_read_u32(structure + offset);
            uint32_t name_offset = fdt_read_u32(structure + offset + 4);
            offset += 8;
            if (!range_valid(offset, size, tree->structure_size) ||
                name_offset >= tree->strings_size)
                return FDT_TRUNCATED;
            const char *name =
                (const char *)tree->blob + tree->strings + name_offset;
            if (strnlen(name, tree->strings_size - name_offset) ==
                tree->strings_size - name_offset)
                return FDT_INVALID;
            if (nodes[depth - 1].cpu_bus &&
                strcmp(name, "timebase-frequency") == 0) {
                if (size != 4 || info->timebase_frequency != 0)
                    return FDT_INVALID;
                info->timebase_frequency = fdt_read_u32(structure + offset);
            }
            if (nodes[depth - 1].chosen &&
                (strcmp(name, "linux,initrd-start") == 0 ||
                 strcmp(name, "linux,initrd-end") == 0)) {
                if (size != 4 && size != 8)
                    return FDT_INVALID;
                uint64_t address = size == 4 ? fdt_read_u32(structure + offset)
                                             : fdt_read_u64(structure + offset);
                if (strcmp(name, "linux,initrd-start") == 0) {
                    if (initrd_start_seen)
                        return FDT_INVALID;
                    initrd_start_seen = true;
                    info->initramfs.base = address;
                } else {
                    if (initrd_end_seen)
                        return FDT_INVALID;
                    initrd_end_seen = true;
                    initrd_end = address;
                }
            }
            if (nodes[depth - 1].chosen && strcmp(name, "bootargs") == 0) {
                if (!bounded_string(structure + offset, size) || bootargs_seen)
                    return FDT_INVALID;
                bootargs_seen = true;
                info->command_line = (const char *)(structure + offset);
                info->command_line_size = size - 1;
            }
            int result =
                set_property(&nodes[depth - 1], name, structure + offset, size);
            if (result != 0)
                return result;
            uint64_t next = ((uint64_t)offset + size + 3) & ~UINT64_C(3);
            if (next > tree->structure_size)
                return FDT_TRUNCATED;
            offset = (uint32_t)next;
        } else if (token == FDT_END) {
            if (initrd_start_seen != initrd_end_seen ||
                (initrd_start_seen && initrd_end <= info->initramfs.base))
                return FDT_INVALID;
            info->initramfs.size =
                initrd_start_seen ? initrd_end - info->initramfs.base : 0;
            return depth == 0 && saw_root ? FDT_OK : FDT_INVALID;
        } else if (token != FDT_NOP) {
            return FDT_INVALID;
        }
    }
    return FDT_TRUNCATED;
}
