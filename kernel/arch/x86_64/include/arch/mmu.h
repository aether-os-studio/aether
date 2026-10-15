#ifndef ARCH_MMU_H
#define ARCH_MMU_H

#include <arch/platform.h>

bool arch_kernel_memory_init(const struct boot_info *info);
void arch_kernel_memory_activate(void);
bool arch_mmu_map_device(uint64_t physical, uint64_t size);
const void *arch_empty_user_root(void);
bool arch_exception_fixup(struct arch_frame *frame);

#endif
