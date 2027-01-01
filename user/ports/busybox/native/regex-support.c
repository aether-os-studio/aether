#include <aether/string.h>
#include <stdint.h>

int strncmp(const char *a, const char *b, size_t size) {
    while (size && *a && *a == *b) {
        ++a;
        ++b;
        --size;
    }
    return size ? (unsigned char)*a - (unsigned char)*b : 0;
}

int strcmp(const char *a, const char *b) { return strncmp(a, b, SIZE_MAX); }

void qsort(void *data, size_t count, size_t size,
           int (*compare)(const void *, const void *)) {
    unsigned char *bytes = data;
    for (size_t gap = count / 2; gap; gap /= 2) {
        for (size_t i = gap; i < count; ++i) {
            for (size_t j = i; j >= gap; j -= gap) {
                unsigned char *a = bytes + (j - gap) * size;
                unsigned char *b = bytes + j * size;
                if (compare(a, b) <= 0)
                    break;
                for (size_t k = 0; k < size; ++k) {
                    unsigned char byte = a[k];
                    a[k] = b[k];
                    b[k] = byte;
                }
            }
        }
    }
}
