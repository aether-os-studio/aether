#ifndef KERNEL_CLOCK_H
#define KERNEL_CLOCK_H

#include <kernel/base.h>

bool clock_init(void);
bool clock_realtime_ns(uint64_t *nanoseconds);

#endif
