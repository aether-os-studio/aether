#ifndef KERNEL_HEAP_H
#define KERNEL_HEAP_H

#include <kernel/base.h>

void *heap_alloc(size_t size);
bool heap_free(void *allocation);

#endif
