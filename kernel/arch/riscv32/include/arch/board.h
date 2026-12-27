#ifndef ARCH_BOARD_H
#define ARCH_BOARD_H

#include <kernel/boot_info.h>

uint64_t riscv_board_dtb(void);
bool riscv_board_boot(struct boot_info *info, const void *fallback);

#endif
