#include <sysdeps/aarch64/sysdep.h>

/* The kernel enables no SME, so there is never ZA state to drop. */
#define CALL_LIBC_ARM_ZA_DISABLE
