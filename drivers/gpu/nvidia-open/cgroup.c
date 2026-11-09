#include <os-interface.h>
#include <stddef.h>

/* RM is built with Linux entry points; the native OS has no cgroup objects. */
#undef os_cgroup_implementation
#undef os_dmem_cgroup_register_region
#undef os_dmem_cgroup_unregister_region
#undef os_dmem_cgroup_try_charge
#undef os_dmem_cgroup_uncharge
#undef os_dmem_cgroup_pool_state_put
#undef os_dmem_cgroup_state_evict_valuable
#undef os_cgroup_get_from_fd
#undef os_cgroup_put
#undef os_cgroup_get
#undef os_cgroup_parent

NvU32 NV_API_CALL os_cgroup_implementation(void) { return OS_CGROUP_IMPL_NONE; }

void *NV_API_CALL os_cgroup_for_pid(int pid, void *info, int implementation) {
    (void)pid;
    (void)info;
    (void)implementation;
    return NULL;
}

void *NV_API_CALL os_cgroup_get_from_fd(NvU32 descriptor) {
    (void)descriptor;
    return NULL;
}

void *NV_API_CALL os_cgroup_parent(void *group) {
    (void)group;
    return NULL;
}

void NV_API_CALL os_cgroup_get(void *group) { (void)group; }
void NV_API_CALL os_cgroup_put(void *group) { (void)group; }

void *NV_API_CALL os_dmem_cgroup_register_region(const char *name, NvU64 size,
                                                 NvU64 precharge, void **pool) {
    (void)name;
    (void)size;
    (void)precharge;
    if (pool != NULL)
        *pool = NULL;
    return NULL;
}

void NV_API_CALL os_dmem_cgroup_unregister_region(void *region, void *pool,
                                                  NvU64 precharge) {
    (void)region;
    (void)pool;
    (void)precharge;
}

NV_STATUS NV_API_CALL os_dmem_cgroup_try_charge(void *region, NvU64 size,
                                                void **pool, void **limit) {
    (void)region;
    (void)size;
    if (pool != NULL)
        *pool = NULL;
    if (limit != NULL)
        *limit = NULL;
    return pool != NULL && limit != NULL ? NV_ERR_NOT_SUPPORTED
                                         : NV_ERR_INVALID_ARGUMENT;
}

void NV_API_CALL os_dmem_cgroup_uncharge(void *pool, NvU64 size) {
    (void)pool;
    (void)size;
}

void NV_API_CALL os_dmem_cgroup_pool_state_put(void *pool) { (void)pool; }

NvBool NV_API_CALL os_dmem_cgroup_state_evict_valuable(void *limit, void *test,
                                                       NvBool ignore_low,
                                                       NvBool *hit_low) {
    (void)limit;
    (void)test;
    (void)ignore_low;
    if (hit_low != NULL)
        *hit_low = NV_FALSE;
    return NV_FALSE;
}
