// SPDX-License-Identifier: MIT

#include <aether/syscall.h>
#include <ffi.h>
#include <stddef.h>

union closure_header {
    max_align_t alignment;
    struct {
        uintptr_t code;
        size_t length;
    } mapping;
};

void *ffi_closure_alloc(size_t size, void **code) {
    *code = NULL;
    size_t total;
    if (__builtin_add_overflow(size, sizeof(union closure_header), &total) ||
        total > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return NULL;
    size_t length = (total + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    uint32_t read_write = AETHER_PROT_READ | AETHER_PROT_WRITE;
    uint32_t read_exec = AETHER_PROT_READ | AETHER_PROT_EXECUTE;
    int64_t memory =
        aether_memory_create_shared(length, read_write | read_exec);
    if (memory < 0)
        return NULL;
    aether_handle_t handle = (aether_handle_t)memory;
    int64_t data = aether_map_any(0, handle, 0, length, read_write);
    if (data < 0) {
        (void)aether_destroy_handle(handle);
        return NULL;
    }
    int64_t instruction = aether_map_any(0, handle, 0, length, read_exec);
    (void)aether_destroy_handle(handle);
    if (instruction < 0) {
        (void)aether_unmap(0, (uintptr_t)data, length);
        return NULL;
    }
    union closure_header *header = (void *)(uintptr_t)data;
    header->mapping.length = length;
    header->mapping.code = (uintptr_t)instruction;
    *code = (void *)((uintptr_t)instruction + sizeof(*header));
    return header + 1;
}

void ffi_closure_free(void *closure) {
    if (closure == NULL)
        return;
    union closure_header *header = (union closure_header *)closure - 1;
    size_t length = header->mapping.length;
    (void)aether_unmap(0, header->mapping.code, length);
    (void)aether_unmap(0, (uintptr_t)header, length);
}
