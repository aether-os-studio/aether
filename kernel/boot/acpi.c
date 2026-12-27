#include <kernel/acpi.h>

#define ACPI_RSDP_SIZE 20
#define ACPI_RSDP_EXTENDED_SIZE 36
#define ACPI_SDT_HEADER_SIZE 36
#define ACPI_MAX_RSDP_SIZE 4096
#define ACPI_MAX_TABLE_SIZE (1024 * 1024)

#define ACPI_AML_NAME_OP 0x08
#define ACPI_AML_ROOT_CHAR 0x5c
#define ACPI_AML_PACKAGE_OP 0x12
#define ACPI_AML_ZERO_OP 0x00
#define ACPI_AML_ONE_OP 0x01
#define ACPI_AML_BYTE_PREFIX 0x0a
#define ACPI_AML_WORD_PREFIX 0x0b
#define ACPI_AML_DWORD_PREFIX 0x0c
#define ACPI_AML_QWORD_PREFIX 0x0e
#define ACPI_SLEEP_TYPE_MAX 7

struct acpi_context {
    const struct acpi_mapper *mapper;
    struct boot_info *info;
};

static uint16_t read16(const uint8_t *data) {
    return (uint16_t)((uint16_t)data[0] | (uint16_t)((uint16_t)data[1] << 8));
}

static uint32_t read32(const uint8_t *data) {
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 |
           (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static uint64_t read64(const uint8_t *data) {
    return (uint64_t)read32(data) | (uint64_t)read32(data + 4) << 32;
}

static const uint8_t *map(const struct acpi_context *context, uint64_t address,
                          size_t size) {
    if (size == 0 || context->mapper->map == NULL)
        return NULL;
    return context->mapper->map(address, size, context->mapper->context);
}

static bool checksum_valid(const uint8_t *data, size_t size) {
    uint8_t checksum = 0;
    for (size_t index = 0; index < size; ++index)
        checksum = (uint8_t)(checksum + data[index]);
    return checksum == 0;
}

static bool signature_is(const uint8_t *table, const char *signature) {
    return memcmp(table, signature, 4) == 0;
}

static struct boot_device *add_device(struct acpi_context *context,
                                      enum boot_device_kind kind) {
    if (context->info->device_count == BOOT_MAX_DEVICES)
        return NULL;
    struct boot_device *device =
        &context->info->devices[context->info->device_count++];
    memset(device, 0, sizeof(*device));
    device->kind = kind;
    return device;
}

static int add_resource(struct boot_device *device,
                        enum boot_resource_type type, uint64_t base,
                        uint64_t size, uint32_t flags) {
    if (size == 0 || base > UINT64_MAX - size ||
        device->resource_count == BOOT_MAX_DEVICE_RESOURCES)
        return ACPI_INVALID;
    device->resources[device->resource_count++] = (struct boot_resource){
        .type = type, .flags = flags, .base = base, .size = size};
    return ACPI_OK;
}

static int add_cpu(struct acpi_context *context, uint64_t identifier) {
    for (size_t index = 0; index < context->info->cpu_count; ++index) {
        if (context->info->cpu_ids[index] == identifier)
            return ACPI_INVALID;
    }
    if (context->info->cpu_count == BOOT_MAX_CPUS)
        return ACPI_CAPACITY;
    context->info->cpu_ids[context->info->cpu_count++] = identifier;
    return ACPI_OK;
}

static bool gas_read(const uint8_t *gas, enum boot_resource_type *type,
                     uint64_t *address) {
    if (gas[0] == 0)
        *type = BOOT_RESOURCE_MMIO;
    else if (gas[0] == 1)
        *type = BOOT_RESOURCE_IOPORT;
    else
        return false;
    *address = read64(gas + 4);
    return *address != 0;
}

static int parse_madt(struct acpi_context *context, const uint8_t *table,
                      size_t length) {
    if (length < 44)
        return ACPI_TRUNCATED;
    struct boot_device *local =
        add_device(context, BOOT_DEVICE_INTERRUPT_CONTROLLER);
    if (local == NULL)
        return ACPI_CAPACITY;
    uint32_t local_address = read32(table + 36);
    if (local_address != 0 && add_resource(local, BOOT_RESOURCE_MMIO,
                                           local_address, 0x1000, 0) != ACPI_OK)
        return ACPI_INVALID;
    /* GICv2: the distributor, then the boot interface's CPU registers. */
    uint64_t distributor = 0, cpu_interface = 0;
    size_t offset = 44;
    while (offset < length) {
        if (length - offset < 2)
            return ACPI_TRUNCATED;
        uint8_t kind = table[offset];
        uint8_t entry_length = table[offset + 1];
        if (entry_length < 2 || entry_length > length - offset)
            return ACPI_INVALID;
        const uint8_t *entry = table + offset;
        if (kind == 0) {
            if (entry_length < 8)
                return ACPI_INVALID;
            if ((read32(entry + 4) & 1) != 0 &&
                add_cpu(context, entry[3]) != ACPI_OK)
                return ACPI_INVALID;
        } else if (kind == 1) {
            if (entry_length < 12)
                return ACPI_INVALID;
            struct boot_device *ioapic =
                add_device(context, BOOT_DEVICE_INTERRUPT_CONTROLLER);
            if (ioapic == NULL)
                return ACPI_CAPACITY;
            ioapic->identifier = read32(entry + 8);
            if (add_resource(ioapic, BOOT_RESOURCE_MMIO, read32(entry + 4),
                             0x20, 0) != ACPI_OK)
                return ACPI_INVALID;
        } else if (kind == 2) {
            if (entry_length < 10)
                return ACPI_INVALID;
            if (context->info->irq_override_count == BOOT_MAX_IRQ_OVERRIDES)
                return ACPI_CAPACITY;
            context->info->irq_overrides[context->info->irq_override_count++] =
                (struct boot_irq_override){.source = entry[3],
                                           .flags = read16(entry + 4),
                                           .global_system_interrupt =
                                               read32(entry + 6)};
        } else if (kind == 9) {
            if (entry_length < 16)
                return ACPI_INVALID;
            if ((read32(entry + 8) & 1) != 0 &&
                add_cpu(context, read32(entry + 4)) != ACPI_OK)
                return ACPI_INVALID;
        } else if (kind == 0x0b) {
            if (entry_length < 76)
                return ACPI_INVALID;
            if ((read32(entry + 12) & 1) != 0) {
                if (add_cpu(context, read64(entry + 68)) != ACPI_OK)
                    return ACPI_INVALID;
                if (cpu_interface == 0)
                    cpu_interface = read64(entry + 32);
            }
        } else if (kind == 0x0c) {
            if (entry_length < 24)
                return ACPI_INVALID;
            distributor = read64(entry + 8);
            local->identifier = entry[20];
        }
        offset += entry_length;
    }
    if (distributor != 0 &&
        (add_resource(local, BOOT_RESOURCE_MMIO, distributor, 0x1000, 0) !=
             ACPI_OK ||
         (cpu_interface != 0 &&
          add_resource(local, BOOT_RESOURCE_MMIO, cpu_interface, 0x2000, 0) !=
              ACPI_OK)))
        return ACPI_INVALID;
    return ACPI_OK;
}

static int parse_hpet(struct acpi_context *context, const uint8_t *table,
                      size_t length) {
    if (length < 52)
        return ACPI_TRUNCATED;
    enum boot_resource_type type;
    uint64_t address;
    if (!gas_read(table + 40, &type, &address))
        return ACPI_INVALID;
    struct boot_device *device = add_device(context, BOOT_DEVICE_TIMER);
    if (device == NULL)
        return ACPI_CAPACITY;
    return add_resource(device, type, address, 0x400, 0);
}

/* The four architected timer PPIs, in the order a device tree lists them. */
static int parse_gtdt(struct acpi_context *context, const uint8_t *table,
                      size_t length) {
    if (length < 80)
        return ACPI_TRUNCATED;
    struct boot_device *device = add_device(context, BOOT_DEVICE_TIMER);
    if (device == NULL)
        return ACPI_CAPACITY;
    static const uint8_t offsets[] = {48, 56, 64, 72};
    for (size_t index = 0; index < ARRAY_SIZE(offsets); ++index) {
        uint32_t interrupt = read32(table + offsets[index]);
        if (interrupt == 0)
            continue;
        if (interrupt < 16 || interrupt >= 32)
            return ACPI_INVALID;
        device->interrupts[index] =
            (struct boot_interrupt){.number = interrupt - 16,
                                    .flags = read32(table + offsets[index] + 4),
                                    .type = 1};
    }
    device->interrupt_count = ARRAY_SIZE(offsets);
    return ACPI_OK;
}

static int parse_spcr(struct acpi_context *context, const uint8_t *table,
                      size_t length) {
    if (length < 80)
        return ACPI_TRUNCATED;
    enum boot_resource_type type;
    uint64_t address;
    if (!gas_read(table + 40, &type, &address))
        return ACPI_INVALID;
    struct boot_device *device = add_device(context, BOOT_DEVICE_SERIAL);
    if (device == NULL)
        return ACPI_CAPACITY;
    device->identifier = table[36];
    return add_resource(device, type, address, 0x100, 0);
}

static int parse_mcfg(struct acpi_context *context, const uint8_t *table,
                      size_t length) {
    if (length < 44 || (length - 44) % 16 != 0)
        return ACPI_INVALID;
    for (size_t offset = 44; offset < length; offset += 16) {
        const uint8_t *entry = table + offset;
        struct boot_device *device = add_device(context, BOOT_DEVICE_PCI_HOST);
        if (device == NULL)
            return ACPI_CAPACITY;
        device->pci_segment = read16(entry + 8);
        device->pci_bus = entry[10];
        device->pci_bus_end = entry[11];
        device->identifier = ((uint64_t)device->pci_segment << 16) |
                             ((uint64_t)device->pci_bus << 8) |
                             device->pci_bus_end;
        if (add_resource(device, BOOT_RESOURCE_MMIO, read64(entry),
                         ((uint64_t)device->pci_bus_end - device->pci_bus + 1) *
                                 UINT64_C(1)
                             << 20,
                         0) != ACPI_OK)
            return ACPI_INVALID;
    }
    return ACPI_OK;
}

static int map_table(struct acpi_context *context, uint64_t address,
                     const uint8_t **table, size_t *length);

/* The sleep type that selects S5 is the SLP_TYPa argument of the DSDT's \_S5
 * package, and firmware picks it: real PCs declare 5, QEMU's DSDT declares 0
 * and answers every other value by doing nothing at all, so a guessed constant
 * leaves the machine running. */
static bool parse_sleep_type(const uint8_t *table, size_t length,
                             uint8_t *sleep_type) {
    static const uint8_t name[] = {'_', 'S', '5', '_'};
    for (size_t offset = ACPI_SDT_HEADER_SIZE; offset + sizeof(name) < length;
         ++offset) {
        /* The name is declared at the root, so it is introduced either by the
         * declaration itself or by the root character that qualifies it. */
        if (table[offset - 1] != ACPI_AML_NAME_OP &&
            (table[offset - 1] != ACPI_AML_ROOT_CHAR ||
             table[offset - 2] != ACPI_AML_NAME_OP))
            continue;
        if (memcmp(table + offset, name, sizeof(name)) != 0)
            continue;
        size_t cursor = offset + sizeof(name);
        if (table[cursor] != ACPI_AML_PACKAGE_OP)
            continue;
        /* The lead byte of a PkgLength says in its top two bits how many
         * bytes follow it, and the element count is the byte after them. */
        ++cursor;
        cursor += (size_t)(table[cursor] >> 6) + 1;
        ++cursor;
        if (cursor >= length)
            continue;
        uint8_t prefix = table[cursor++];
        size_t width = 0;
        uint64_t value = 0;
        switch (prefix) {
        case ACPI_AML_ZERO_OP:
            break;
        case ACPI_AML_ONE_OP:
            value = 1;
            break;
        case ACPI_AML_BYTE_PREFIX:
            width = 1;
            break;
        case ACPI_AML_WORD_PREFIX:
            width = 2;
            break;
        case ACPI_AML_DWORD_PREFIX:
            width = 4;
            break;
        case ACPI_AML_QWORD_PREFIX:
            width = 8;
            break;
        default:
            continue;
        }
        if (width != 0) {
            if (length - cursor < width)
                continue;
            for (size_t index = 0; index < width; ++index)
                value |= (uint64_t)table[cursor + index] << (8 * index);
        }
        if (value > ACPI_SLEEP_TYPE_MAX)
            continue;
        *sleep_type = (uint8_t)value;
        return true;
    }
    return false;
}

static int parse_fadt(struct acpi_context *context, const uint8_t *table,
                      size_t length) {
    if (length < 116)
        return ACPI_TRUNCATED;
    context->info->power.sci_interrupt = read16(table + 46);
    /* PM1a_CNT_BLK sits at offset 64 in every revision of the FADT. */
    uint32_t pm1a_control = read32(table + 64);
    if (pm1a_control != 0 && pm1a_control <= UINT16_MAX) {
        struct boot_power_interface *power = &context->info->power;
        const uint8_t *dsdt;
        size_t dsdt_length;
        /* X_DSDT supersedes the 32-bit DSDT field where the FADT is long enough
         * to carry it. */
        uint64_t dsdt_address =
            length >= 148 ? read64(table + 140) : read32(table + 40);
        power->present = true;
        power->pm1a_control = (uint16_t)pm1a_control;
        power->sleep_type = BOOT_SLEEP_TYPE_S5;
        /* A firmware whose DSDT cannot be read keeps the default. */
        if (dsdt_address != 0 &&
            map_table(context, dsdt_address, &dsdt, &dsdt_length) == ACPI_OK)
            (void)parse_sleep_type(dsdt, dsdt_length, &power->sleep_type);
    }
    if (length >= 129) {
        enum boot_resource_type type;
        uint64_t address;
        if (gas_read(table + 116, &type, &address)) {
            context->info->power.present = true;
            context->info->power.reset = (struct boot_resource){
                .type = type, .base = address, .size = 1};
            context->info->power.reset_value = table[128];
        }
    }
    /* ARM_BOOT_ARCH: PSCI_COMPLIANT and PSCI_USE_HVC. */
    if (length >= 131 && (read16(table + 129) & 1) != 0) {
        struct boot_device *device = add_device(context, BOOT_DEVICE_POWER);
        if (device == NULL)
            return ACPI_CAPACITY;
        if ((read16(table + 129) & 2) != 0)
            device->flags |= BOOT_DEVICE_POWER_HVC;
    }
    if (length >= 220) {
        enum boot_resource_type type;
        uint64_t address;
        if (gas_read(table + 208, &type, &address)) {
            struct boot_device *device = add_device(context, BOOT_DEVICE_TIMER);
            if (device == NULL)
                return ACPI_CAPACITY;
            if (add_resource(device, type, address, 4, 0) != ACPI_OK)
                return ACPI_INVALID;
        }
    } else if (read32(table + 76) != 0) {
        struct boot_device *device = add_device(context, BOOT_DEVICE_TIMER);
        if (device == NULL)
            return ACPI_CAPACITY;
        if (add_resource(device, BOOT_RESOURCE_IOPORT, read32(table + 76), 4,
                         0) != ACPI_OK)
            return ACPI_INVALID;
    }
    return ACPI_OK;
}

static int parse_table(struct acpi_context *context, const uint8_t *table,
                       size_t length) {
    if (signature_is(table, "APIC"))
        return parse_madt(context, table, length);
    if (signature_is(table, "HPET"))
        return parse_hpet(context, table, length);
    if (signature_is(table, "GTDT"))
        return parse_gtdt(context, table, length);
    if (signature_is(table, "SPCR"))
        return parse_spcr(context, table, length);
    if (signature_is(table, "MCFG"))
        return parse_mcfg(context, table, length);
    if (signature_is(table, "FACP"))
        return parse_fadt(context, table, length);
    return ACPI_OK;
}

static int map_table(struct acpi_context *context, uint64_t address,
                     const uint8_t **table, size_t *length) {
    const uint8_t *header = map(context, address, ACPI_SDT_HEADER_SIZE);
    if (header == NULL)
        return ACPI_TRUNCATED;
    uint32_t table_length = read32(header + 4);
    if (table_length < ACPI_SDT_HEADER_SIZE ||
        table_length > ACPI_MAX_TABLE_SIZE)
        return ACPI_INVALID;
    const uint8_t *data = map(context, address, table_length);
    if (data == NULL)
        return ACPI_TRUNCATED;
    if (!checksum_valid(data, table_length))
        return ACPI_INVALID;
    *table = data;
    *length = table_length;
    return ACPI_OK;
}

int acpi_scan(const struct acpi_mapper *mapper, uint64_t rsdp_address,
              struct boot_info *info) {
    if (mapper == NULL || mapper->map == NULL || info == NULL)
        return ACPI_INVALID;
    struct acpi_context context = {.mapper = mapper, .info = info};
    const uint8_t *rsdp = map(&context, rsdp_address, ACPI_RSDP_EXTENDED_SIZE);
    if (rsdp == NULL || memcmp(rsdp, "RSD PTR ", 8) != 0 ||
        !checksum_valid(rsdp, ACPI_RSDP_SIZE))
        return ACPI_INVALID;
    uint32_t rsdp_length = rsdp[15] >= 2 ? read32(rsdp + 20) : ACPI_RSDP_SIZE;
    if (rsdp_length < ACPI_RSDP_SIZE || rsdp_length > ACPI_MAX_RSDP_SIZE)
        return ACPI_INVALID;
    rsdp = map(&context, rsdp_address, rsdp_length);
    if (rsdp == NULL || !checksum_valid(rsdp, rsdp_length))
        return ACPI_INVALID;
    info->device_count = 0;
    info->cpu_count = 0;
    info->irq_override_count = 0;
    info->power = (struct boot_power_interface){0};
    info->firmware = (struct boot_blob){.source = BOOT_FIRMWARE_ACPI,
                                        .data = rsdp,
                                        .base = rsdp_address,
                                        .size = rsdp_length};
    bool extended = rsdp[15] >= 2 && read64(rsdp + 24) != 0;
    uint64_t root_address = extended ? read64(rsdp + 24) : read32(rsdp + 16);
    if (root_address == 0)
        return ACPI_INVALID;
    const uint8_t *root;
    size_t root_length;
    int result = map_table(&context, root_address, &root, &root_length);
    if (result != ACPI_OK)
        return result;
    bool xsdt = extended && signature_is(root, "XSDT");
    bool rsdt = signature_is(root, "RSDT");
    if ((!xsdt && !rsdt) || root_length < ACPI_SDT_HEADER_SIZE)
        return ACPI_INVALID;
    size_t entry_size = xsdt ? 8 : 4;
    if ((root_length - ACPI_SDT_HEADER_SIZE) % entry_size != 0)
        return ACPI_INVALID;
    for (size_t offset = ACPI_SDT_HEADER_SIZE; offset < root_length;
         offset += entry_size) {
        uint64_t address = xsdt ? read64(root + offset) : read32(root + offset);
        if (address == 0)
            return ACPI_INVALID;
        const uint8_t *table;
        size_t length;
        result = map_table(&context, address, &table, &length);
        if (result != ACPI_OK)
            return result;
        result = parse_table(&context, table, length);
        if (result != ACPI_OK)
            return result;
    }
    return ACPI_OK;
}
