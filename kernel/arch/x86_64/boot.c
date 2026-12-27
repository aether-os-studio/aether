#include <arch/platform.h>
#include <kernel/acpi.h>

#define BOOT_PARAMS_SIZE 4096
#define BOOT_PROTOCOL_VERSION 0x0208
#define E820_ENTRY_SIZE 20
#define E820_RAM 1
#define COMMAND_LINE_MAX BOOT_COMMAND_LINE_MAX
#define AP_TRAMPOLINE_BASE UINT64_C(0x8000)

static char command_line[COMMAND_LINE_MAX + 1];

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

static bool add_region(struct boot_region *regions, size_t *count,
                       uint64_t base, uint64_t size) {
    if (size == 0 || base > UINT64_MAX - size)
        return false;
    if (*count != 0) {
        struct boot_region *previous = &regions[*count - 1];
        if (previous->base + previous->size == base) {
            previous->size += size;
            return true;
        }
    }
    if (*count == BOOT_MAX_REGIONS)
        return false;
    regions[(*count)++] = (struct boot_region){base, size};
    return true;
}

static const void *acpi_map(uint64_t address, size_t size, void *context) {
    (void)context;
    if (!range_valid(address, size, PHYSICAL_LIMIT))
        return NULL;
    return phys_to_virt(address);
}

static uint64_t find_rsdp(void) {
    const uint8_t *bios = phys_to_virt(0);
    uint64_t ebda = (uint64_t)read16(bios + 0x40e) << 4;
    const struct boot_region regions[] = {{ebda, 1024}, {0xe0000, 0x20000}};
    for (size_t region = 0; region < ARRAY_SIZE(regions); ++region) {
        if (!range_valid(regions[region].base, regions[region].size,
                         PHYSICAL_LIMIT))
            continue;
        const uint8_t *start = phys_to_virt(regions[region].base);
        for (size_t offset = 0; offset + 8 <= regions[region].size;
             offset += 16) {
            if (memcmp(start + offset, "RSD PTR ", 8) == 0)
                return regions[region].base + offset;
        }
    }
    return 0;
}

/* Under UEFI the RSDP is in the system table GRUB passes in efi_info. */
static uint64_t efi_rsdp(const uint8_t *parameters) {
    static const uint8_t acpi20[16] = {0x71, 0xe8, 0x68, 0x88, 0xf1, 0xe4,
                                       0xd3, 0x11, 0xbc, 0x22, 0x00, 0x80,
                                       0xc7, 0x3c, 0x88, 0x81};
    if (memcmp(parameters + 0x1c0, "EL64", 4) != 0)
        return 0;
    uint64_t table =
        (uint64_t)read32(parameters + 0x1d8) << 32 | read32(parameters + 0x1c4);
    if (!range_valid(table, 120, PHYSICAL_LIMIT))
        return 0;
    const uint8_t *system = phys_to_virt(table);
    uint64_t count = read64(system + 104);
    uint64_t entries = read64(system + 112);
    if (count > 1024 || !range_valid(entries, count * 24, PHYSICAL_LIMIT))
        return 0;
    const uint8_t *entry = phys_to_virt(entries);
    for (uint64_t index = 0; index < count; ++index, entry += 24) {
        if (memcmp(entry, acpi20, sizeof(acpi20)) == 0)
            return read64(entry + 16);
    }
    return 0;
}

static bool add_legacy_device(struct boot_info *info,
                              enum boot_device_kind kind,
                              enum boot_resource_type type, uint64_t base,
                              uint64_t size) {
    if (boot_device_find(info, kind) != NULL)
        return true;
    if (info->device_count == BOOT_MAX_DEVICES)
        return false;
    struct boot_device *device = &info->devices[info->device_count++];
    *device = (struct boot_device){.kind = kind, .resource_count = 1};
    device->resources[0] =
        (struct boot_resource){.type = type, .base = base, .size = size};
    return true;
}

static bool read_framebuffer(const uint8_t *parameters,
                             struct boot_info *info) {
    /* Linux boot protocol screen_info: VESA linear framebuffer or EFI GOP. */
    if (parameters[0x0f] != 0x23 && parameters[0x0f] != 0x70)
        return true;
    struct aether_framebuffer_info fb = {
        .address = read32(parameters + 0x18),
        .width = read16(parameters + 0x12),
        .height = read16(parameters + 0x14),
        .stride = read16(parameters + 0x24),
        .bits_per_pixel = (uint8_t)read16(parameters + 0x16),
        .red_size = parameters[0x26],
        .red_shift = parameters[0x27],
        .green_size = parameters[0x28],
        .green_shift = parameters[0x29],
        .blue_size = parameters[0x2a],
        .blue_shift = parameters[0x2b],
    };
    if ((read32(parameters + 0x36) & 2U) != 0)
        fb.address |= (uint64_t)read32(parameters + 0x3a) << 32;
    fb.size = (uint64_t)fb.stride * fb.height;
    /* A device window, not RAM: a GPU's aperture is often far above the direct
     * map, as on hybrid laptops whose panel scans out of a 64-bit BAR. */
    if (!aether_framebuffer_valid(&fb) ||
        !range_valid(fb.address, fb.size, DEVICE_LIMIT))
        return true;
    /* The reservation keeps the allocator off pixels firmware put in RAM, and
     * only the RAM window can hold such pages. */
    if (fb.address < PHYSICAL_LIMIT &&
        !add_region(info->reserved, &info->reserved_count, fb.address,
                    MIN(fb.size, PHYSICAL_LIMIT - fb.address)))
        return false;
    info->framebuffer = fb;
    return true;
}

bool arch_boot_info(const void *argument, uint64_t boot_level,
                    struct boot_info *info) {
    (void)boot_level;
    if (argument == NULL || info == NULL)
        return false;
    const uint8_t *parameters = argument;
    if (read32(parameters + 0x202) != UINT32_C(0x53726448) ||
        read16(parameters + 0x206) < BOOT_PROTOCOL_VERSION)
        return false;
    memset(info, 0, sizeof(*info));
    size_t entries = parameters[0x1e8];
    if (entries > 128)
        return false;
    for (size_t index = 0; index < entries; ++index) {
        const uint8_t *entry = parameters + 0x2d0 + index * E820_ENTRY_SIZE;
        uint64_t base = read64(entry);
        uint64_t size = read64(entry + 8);
        if (read32(entry + 16) != E820_RAM || base >= PHYSICAL_LIMIT)
            continue;
        size = MIN(size, PHYSICAL_LIMIT - base);
        if (!add_region(info->memory, &info->memory_count, base, size))
            return false;
    }
    if (info->memory_count == 0)
        return false;
    uint64_t parameters_physical = virt_to_phys(argument);
    if (!add_region(info->reserved, &info->reserved_count, parameters_physical,
                    BOOT_PARAMS_SIZE))
        return false;
    if (!add_region(info->reserved, &info->reserved_count, AP_TRAMPOLINE_BASE,
                    PAGE_SIZE))
        return false;
    if (!read_framebuffer(parameters, info))
        return false;

    uint64_t initramfs =
        (uint64_t)read32(parameters + 0x0c0) << 32 | read32(parameters + 0x218);
    uint64_t initramfs_size =
        (uint64_t)read32(parameters + 0x0c4) << 32 | read32(parameters + 0x21c);
    if (initramfs_size != 0) {
        if (!range_valid(initramfs, initramfs_size, PHYSICAL_LIMIT))
            return false;
        info->initramfs = (struct boot_region){initramfs, initramfs_size};
    }

    uint64_t command =
        (uint64_t)read32(parameters + 0x0c8) << 32 | read32(parameters + 0x228);
    size_t command_capacity = read32(parameters + 0x238);
    if (command != 0 && command_capacity != 0) {
        command_capacity = MIN(command_capacity, (size_t)COMMAND_LINE_MAX);
        if (!range_valid(command, command_capacity, PHYSICAL_LIMIT))
            return false;
        const char *source = phys_to_virt(command);
        size_t length = strnlen(source, command_capacity);
        if (length == command_capacity)
            return false;
        memcpy(command_line, source, length + 1);
        info->command_line = command_line;
        info->command_line_size = length;
    }

    uint64_t rsdp = read64(parameters + 0x70);
    if (rsdp == 0)
        rsdp = efi_rsdp(parameters);
    if (rsdp == 0)
        rsdp = find_rsdp();
    struct acpi_mapper mapper = {.map = acpi_map};
    if (rsdp == 0 || acpi_scan(&mapper, rsdp, info) != ACPI_OK)
        return false;
    return add_legacy_device(info, BOOT_DEVICE_SERIAL, BOOT_RESOURCE_IOPORT,
                             0x3f8, 8) &&
           add_legacy_device(info, BOOT_DEVICE_RTC, BOOT_RESOURCE_IOPORT, 0x70,
                             2);
}
