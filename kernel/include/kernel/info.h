#ifndef KERNEL_INFO_H
#define KERNEL_INFO_H

#include <kernel/boot_info.h>

struct address_space;

void kernel_info_init(const struct boot_info *info);
int64_t kernel_info_read(struct address_space *space, uint64_t selector,
                         uint64_t offset, uint64_t buffer, size_t capacity);

#endif
