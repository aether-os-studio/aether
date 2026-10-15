#include <arch/board.h>
#include <assert.h>
#include <stdio.h>

static unsigned char archive[4096];

static struct boot_info platform(void) {
    struct boot_info info = {0};
    info.memory[0] = (struct boot_region){0x40000000, 0x1000000};
    info.memory_count = 1;
    return info;
}

int main(void) {
    memset(archive, '0', 110);
    memcpy(archive, "070701", 6);
    memcpy(archive + 94, "0000000B", 8);
    memcpy(archive + 110, "TRAILER!!!", 11);
    struct boot_info info = platform();
    assert(riscv_board_dtb() == 0x40f40000);
    assert(riscv_board_boot(&info, archive));
    assert(info.initramfs.base == 0x40100000 && info.initramfs.size == 124);
    assert(info.reserved_count == 1);
    assert(info.reserved[0].base == 0x40f80000);
    assert(info.reserved[0].size == 0x80000);

    info = platform();
    info.initramfs = (struct boot_region){0x40800000, 0x1000};
    assert(riscv_board_boot(&info, NULL));
    assert(info.initramfs.base == 0x40800000 && info.initramfs.size == 0x1000);

    info = platform();
    archive[0] = 'x';
    assert(!riscv_board_boot(&info, archive));
    info = platform();
    assert(!riscv_board_boot(&info, NULL));
    info = platform();
    info.memory[0].size = 0x800000;
    assert(!riscv_board_boot(&info, archive));
    info = platform();
    info.reserved_count = BOOT_MAX_REGIONS;
    assert(!riscv_board_boot(&info, archive));
    puts("RISCV BOARD TEST PASS: firmware reservation, DTB priority, bounded "
         "CPIO fallback");
    return 0;
}
