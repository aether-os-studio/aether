#include <sys/mman.h>

int munlockall(void) {
    /* Unlocking does not enable eviction on a kernel without a reclaim path. */
    return 0;
}
