#include "pci.h"
#include "hotplug.h"
#include <aether/device.h>
#include <aether/format.h>
#include <aether/syscall.h>

int64_t posix_pci_open(aether_handle_t authority, uint64_t index,
                       uint64_t *length) {
    if (!authority || index > UINT32_MAX)
        return AETHER_NOT_FOUND;
    struct aether_device_info info;
    int64_t n = aether_get_kernel_info(
        AETHER_INFO_DEVICES, index * sizeof(info), &info, sizeof(info));
    if (n != sizeof(info) || info.index != index ||
        info.kind != AETHER_DEVICE_PCI_BAR)
        return AETHER_NOT_FOUND;
    int64_t bar = aether_device_open(authority, info.index);
    if (bar >= 0)
        *length = info.size;
    return bar;
}

int64_t posix_pci_describe(aether_handle_t authority,
                           const struct aether_device_info *info,
                           char slot[POSIX_PCI_SLOT_SIZE],
                           char alias[POSIX_PCI_ALIAS_SIZE]) {
    int64_t id = aether_device_config(authority, info->index, 0, 4);
    if (id < 0 ||
        (uint32_t)id != ((uint32_t)info->pci_device << 16 | info->pci_vendor))
        return AETHER_NOT_FOUND;
    int64_t revision = aether_device_config(authority, info->index, 8, 4);
    if (revision < 0 || revision == UINT32_MAX)
        return AETHER_NOT_FOUND;
    usnprintf(slot, POSIX_PCI_SLOT_SIZE, "%04x:%02x:%02x.%x", info->pci_segment,
              info->pci_bus, info->pci_slot, info->pci_function);
    usnprintf(alias, POSIX_PCI_ALIAS_SIZE,
              "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X", info->pci_vendor,
              info->pci_device, info->pci_subsystem_vendor,
              info->pci_subsystem_device, (unsigned)(revision >> 24),
              (unsigned)(revision >> 16) & 255U,
              (unsigned)(revision >> 8) & 255U);
    return revision;
}

void posix_pci_publish(aether_handle_t authority) {
    struct aether_device_info info;
    for (uint64_t offset = 0;
         aether_get_kernel_info(AETHER_INFO_DEVICES, offset, &info,
                                sizeof(info)) == sizeof(info);
         offset += sizeof(info)) {
        if (info.resource != AETHER_DEVICE_RESOURCE_PCI_FUNCTION_CONFIG)
            continue;
        char slot[POSIX_PCI_SLOT_SIZE], alias[POSIX_PCI_ALIAS_SIZE];
        int64_t revision = posix_pci_describe(authority, &info, slot, alias);
        if (revision < 0)
            continue;
        char path[sizeof("bus/pci/devices/") + sizeof(slot)];
        usnprintf(path, sizeof(path), "bus/pci/devices/%s", slot);
        struct aether_archive_entry existing;
        if (posix_hotplug_lookup(path, &existing) == AETHER_OK)
            continue;
        /* The common header is safe to expose to unprivileged readers. */
        char config[64];
        size_t config_size = 0;
        for (; config_size < sizeof(config); config_size += 4) {
            int64_t word = aether_device_config(authority, info.index,
                                                (uint32_t)config_size, 4);
            if (word < 0)
                break;
            for (size_t byte = 0; byte < 4; ++byte)
                config[config_size + byte] =
                    (char)((uint64_t)word >> (8 * byte));
        }
        char vendor[sizeof("0xffff")], device[sizeof(vendor)],
            subsystem_vendor[sizeof(vendor)], subsystem_device[sizeof(vendor)],
            rev[sizeof("0xff")], class[sizeof("0xffffff")];
        usnprintf(vendor, sizeof(vendor), "0x%04x", info.pci_vendor);
        usnprintf(device, sizeof(device), "0x%04x", info.pci_device);
        usnprintf(subsystem_vendor, sizeof(subsystem_vendor), "0x%04x",
                  info.pci_subsystem_vendor);
        usnprintf(subsystem_device, sizeof(subsystem_device), "0x%04x",
                  info.pci_subsystem_device);
        usnprintf(rev, sizeof(rev), "0x%02x", (unsigned)revision & 255U);
        usnprintf(class, sizeof(class), "0x%06x", (unsigned)(revision >> 8));
        char properties[sizeof("PCI_CLASS=FFFFFF\nPCI_ID=FFFF:FFFF\n"
                               "PCI_SUBSYS_ID=FFFF:FFFF\nPCI_SLOT_NAME=\n"
                               "MODALIAS=\n") +
                        sizeof(slot) + sizeof(alias)];
        usnprintf(properties, sizeof(properties),
                  "PCI_CLASS=%X\nPCI_ID=%04X:%04X\nPCI_SUBSYS_ID=%04X:%04X\n"
                  "PCI_SLOT_NAME=%s\nMODALIAS=%s\n",
                  (unsigned)(revision >> 8), info.pci_vendor, info.pci_device,
                  info.pci_subsystem_vendor, info.pci_subsystem_device, slot,
                  alias);
        const struct hotplug_attribute attrs[] = {
            {.name = "vendor", .value = vendor},
            {.name = "device", .value = device},
            {.name = "subsystem_vendor", .value = subsystem_vendor},
            {.name = "subsystem_device", .value = subsystem_device},
            {.name = "revision", .value = rev},
            {.name = "class", .value = class},
            {.name = "modalias", .value = alias},
            {.name = "config", .value = config, .length = config_size},
        };
        size_t count = sizeof(attrs) / sizeof(attrs[0]);
        (void)posix_hotplug_add("pci", slot, properties, attrs,
                                config_size != 0 ? count : count - 1);
    }
}
