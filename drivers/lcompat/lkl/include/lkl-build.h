#ifndef AETHER_LKL_BUILD_H
#define AETHER_LKL_BUILD_H

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>

/* Types used by the upstream LKL inline syscall wrappers. */
typedef int64_t off_t;
typedef uint32_t mode_t;
typedef uint64_t dev_t;
#endif

#endif
