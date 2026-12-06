#include <sys/mman.h>

#include "aether-libc.h"

int munlock(const void *address, size_t length) {
    return __aether_lock_range(address, length);
}
