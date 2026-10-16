#include <arch/board.h>
#include <aether/archive.h>
#include <board.h>

uint64_t riscv_board_dtb(void) { return BOARD_DTB_BASE; }

static bool in_ram(const struct boot_info *info, uint64_t base, uint64_t size) {
    for (size_t index = 0; index < info->memory_count; ++index) {
        const struct boot_region *region = &info->memory[index];
        if (base >= region->base &&
            range_valid(base - region->base, size, region->size))
            return true;
    }
    return false;
}

bool riscv_board_boot(struct boot_info *info, const void *fallback) {
    if (BOARD_FIRMWARE_SIZE != 0) {
        if (info->reserved_count == BOOT_MAX_REGIONS ||
            !in_ram(info, BOARD_FIRMWARE_BASE, BOARD_FIRMWARE_SIZE))
            return false;
        info->reserved[info->reserved_count++] =
            (struct boot_region){BOARD_FIRMWARE_BASE, BOARD_FIRMWARE_SIZE};
    }

    if (info->initramfs.size != 0 || BOARD_INITRAMFS_LIMIT == 0)
        return true;
    if (fallback == NULL ||
        !in_ram(info, BOARD_INITRAMFS_BASE, BOARD_INITRAMFS_LIMIT))
        return false;

    const struct aether_archive archive = {fallback, BOARD_INITRAMFS_LIMIT};
    struct aether_archive_entry entry;
    size_t cursor = 0;
    int result;
    do {
        result = aether_archive_next(&archive, &cursor, &entry);
    } while (result == AETHER_OK);
    if (result != AETHER_NOT_FOUND)
        return false;
    info->initramfs = (struct boot_region){BOARD_INITRAMFS_BASE, cursor};
    return true;
}
