#ifndef KERNEL_PAGE_H
#define KERNEL_PAGE_H

#include <kernel/boot_info.h>

#define PAGE_MAX_ORDER 27

bool page_init(const struct boot_info *info, struct boot_region kernel_image);
/* Transfer the exclusive boot archive once; each page is freed separately. */
bool page_take_initramfs(uint64_t base, size_t size);
void *page_alloc(unsigned int order);
/* A block that lies wholly below the physical address `end`. */
void *page_alloc_below(unsigned int order, uint64_t end);
bool page_free(void *allocation);
/* References to order-zero pages, used by private COW memory objects. */
bool page_retain(void *allocation);
uint32_t page_references(const void *allocation);
size_t page_available(void);
size_t page_total(void);
size_t page_allocation_size(const void *allocation);

#endif
