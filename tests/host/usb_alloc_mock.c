#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <aether/umalloc.h>

size_t usb_test_allocations;
int usb_test_fail_after = -1;

void *ucalloc(size_t count, size_t size) {
    if (usb_test_fail_after == 0)
        return NULL;
    if (usb_test_fail_after > 0)
        --usb_test_fail_after;
    void *memory = calloc(count, size);
    if (memory != NULL)
        ++usb_test_allocations;
    return memory;
}

void ufree(void *memory) {
    if (memory != NULL) {
        assert(usb_test_allocations > 0);
        --usb_test_allocations;
        free(memory);
    }
}
