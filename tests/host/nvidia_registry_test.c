#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/gpu/nvidia-open/registry.c"

static bool fail_stack, fail_read, use_altstack = true;
static size_t allocations, writes, fail_write;
static NvU32 requested_level = UINT32_MAX, debug_setting;

NV_STATUS nvidia_stack_create(nvidia_stack_t **out) {
    *out = NULL;
    if (fail_stack)
        return NV_ERR_NO_MEMORY;
    if (use_altstack) {
        *out = malloc(sizeof(**out));
        assert(*out != NULL);
        ++allocations;
    }
    return NV_OK;
}

void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}

NV_STATUS rm_write_registry_dword(nvidia_stack_t *stack, nv_state_t *nv,
                                  const char *key, NvU32 value) {
    assert((stack != NULL) == use_altstack && nv == NULL);
    assert(writes < 3 && strcmp(key, nv_parms[writes].name) == 0);
    assert(value == *nv_parms[writes].data);
    return ++writes == fail_write ? NV_ERR_OPERATING_SYSTEM : NV_OK;
}

NV_STATUS rm_read_registry_dword(nvidia_stack_t *stack, nv_state_t *nv,
                                 const char *key, NvU32 *value) {
    assert((stack != NULL) == use_altstack && nv == NULL);
    assert(strcmp(key, "ResmanDebugLevel") == 0);
    if (fail_read)
        return NV_ERR_OPERATING_SYSTEM;
    *value = requested_level;
    return NV_OK;
}

void os_dbg_set_level(NvU32 level) { debug_setting = level; }

int main(void) {
    assert(os_registry_init() == NV_OK && writes == 3 && allocations == 0);
    for (fail_write = 1; fail_write <= 3; ++fail_write) {
        writes = 0;
        assert(os_registry_init() == NV_ERR_OPERATING_SYSTEM);
        assert(writes == fail_write && allocations == 0);
    }
    writes = fail_write = 0;
    fail_stack = true;
    assert(os_registry_init() == NV_ERR_NO_MEMORY && writes == 0);
    os_dbg_init();
    assert(debug_setting == 0 && allocations == 0);
    fail_stack = false;
    requested_level = 0x30;
    os_dbg_init();
    assert(debug_setting == 0x30 && allocations == 0);
    requested_level = UINT32_MAX;
    os_dbg_init();
    assert(debug_setting == 0x30 && allocations == 0);
    fail_read = true;
    os_dbg_init();
    assert(debug_setting == 0x30 && allocations == 0);
    use_altstack = false;
    assert(os_registry_init() == NV_OK && writes == 3 && allocations == 0);
    puts("NVIDIA upstream registry defaults and cleanup passed");
    return 0;
}
