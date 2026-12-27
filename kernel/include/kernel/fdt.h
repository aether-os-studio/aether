#ifndef KERNEL_FDT_H
#define KERNEL_FDT_H

#include <kernel/boot_info.h>

#define FDT_MAX_DEPTH 32

enum fdt_result {
    FDT_OK = 0,
    FDT_INVALID = -1,
    FDT_TRUNCATED = -2,
    FDT_CAPACITY = -3,
    FDT_UNSUPPORTED = -4
};

struct fdt {
    const uint8_t *blob;
    uint32_t size;
    uint32_t structure;
    uint32_t structure_size;
    uint32_t strings;
    uint32_t strings_size;
    uint32_t reservations;
    /* Report generic ECAM hosts; only callers that scan PCI ask for them. */
    bool pci_hosts;
};

uint32_t fdt_read_u32(const void *pointer);
uint64_t fdt_read_u64(const void *pointer);
int fdt_open(struct fdt *tree, const void *blob, size_t available);
int fdt_scan(const struct fdt *tree, struct boot_info *info);

#endif
