#ifndef KERNEL_ACPI_H
#define KERNEL_ACPI_H

#include <kernel/boot_info.h>

enum acpi_result {
    ACPI_OK = 0,
    ACPI_INVALID = -1,
    ACPI_TRUNCATED = -2,
    ACPI_CAPACITY = -3,
    ACPI_UNSUPPORTED = -4
};

struct acpi_mapper {
    const void *(*map)(uint64_t address, size_t size, void *context);
    void *context;
};

int acpi_scan(const struct acpi_mapper *mapper, uint64_t rsdp_address,
              struct boot_info *info);

#endif
