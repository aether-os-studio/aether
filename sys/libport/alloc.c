#include "port.h"

void *malloc(size_t size) {
    void *memory = umalloc(size);
    if (!memory && size)
        errno = ENOMEM;
    return memory;
}

void *calloc(size_t count, size_t size) {
    void *memory = ucalloc(count, size);
    if (!memory && count && size)
        errno = ENOMEM;
    return memory;
}

void *realloc(void *pointer, size_t size) {
    void *memory = urealloc(pointer, size);
    if (!memory && size)
        errno = ENOMEM;
    return memory;
}

void free(void *pointer) { ufree(pointer); }
