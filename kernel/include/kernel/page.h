#ifndef KERNEL_PAGE_H
#define KERNEL_PAGE_H

#include <kernel/boot_info.h>

#define PAGE_MAX_ORDER 27

bool page_init(const struct boot_info *info, struct boot_region kernel_image);
void *page_alloc(unsigned int order);
bool page_free(void *allocation);
size_t page_available(void);
size_t page_total(void);
size_t page_allocation_size(const void *allocation);

#endif
