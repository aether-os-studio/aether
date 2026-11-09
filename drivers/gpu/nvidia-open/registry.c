#include "thread.h"
#include <aether/umalloc.h>
#include <os-interface.h>

#define NV_DEFINE_REGISTRY_KEY_TABLE
#include <nv-reg.h>

NV_STATUS NV_API_CALL os_registry_init(void) {
    nvidia_stack_t *stack;
    NV_STATUS result = nvidia_stack_create(&stack);
    if (result != NV_OK)
        return result;
    for (nv_parm_t *entry = nv_parms; entry->name != NULL; ++entry) {
        result =
            rm_write_registry_dword(stack, NULL, entry->name, *entry->data);
        if (result != NV_OK)
            break;
    }
    ufree(stack);
    return result;
}

void NV_API_CALL os_dbg_init(void) {
    nvidia_stack_t *stack;
    if (nvidia_stack_create(&stack) != NV_OK)
        return;
    NvU32 level;
    NV_STATUS result =
        rm_read_registry_dword(stack, NULL, "ResmanDebugLevel", &level);
    ufree(stack);
    if (result == NV_OK && level != UINT32_MAX)
        os_dbg_set_level(level);
}
