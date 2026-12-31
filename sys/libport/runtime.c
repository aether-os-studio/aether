#include "port.h"

void *aligned_alloc(size_t alignment, size_t size) {
    if (!alignment || (alignment & (alignment - 1))) {
        errno = EINVAL;
        return NULL;
    }
    void *ptr = umemalign(alignment, size);
    if (!ptr)
        errno = ENOMEM;
    return ptr;
}

int posix_memalign(void **out, size_t alignment, size_t size) {
    if (alignment < sizeof(void *) || (alignment & (alignment - 1)))
        return EINVAL;
    void *p = umemalign(alignment, size);
    if (!p)
        return ENOMEM;
    *out = p;
    return 0;
}

int strerror_r(int error, char *buf, size_t size) {
    const char *str = strerror(error);
    size_t length = strlen(str);
    if (size) {
        size_t n = length < size ? length : size - 1;
        memcpy(buf, str, n);
        buf[n] = 0;
    }
    return length < size ? 0 : ERANGE;
}
