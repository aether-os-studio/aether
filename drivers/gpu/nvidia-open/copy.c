#include <aether/string.h>
#include <cdev-server.h>
#include <nvidia-modeset-os-interface.h>
#include <os-interface.h>

/* A user pointer names the memory of the client whose request is running;
 * outside a request only RM's own kernel-side callers copy. */
static NV_STATUS copy_in(void *destination, uint64_t source, size_t size) {
    if (size == 0)
        return NV_OK;
    if (destination == NULL || source == 0)
        return NV_ERR_INVALID_ADDRESS;
    if (cdev_in_request())
        return cdev_copy_in(destination, source, size) == AETHER_OK
                   ? NV_OK
                   : NV_ERR_INVALID_ADDRESS;
    memcpy(destination, (const void *)(uintptr_t)source, size);
    return NV_OK;
}

static NV_STATUS copy_out(uint64_t destination, const void *source,
                          size_t size) {
    if (size == 0)
        return NV_OK;
    if (destination == 0 || source == NULL)
        return NV_ERR_INVALID_ADDRESS;
    if (cdev_in_request())
        return cdev_copy_out(destination, source, size) == AETHER_OK
                   ? NV_OK
                   : NV_ERR_INVALID_ADDRESS;
    memcpy((void *)(uintptr_t)destination, source, size);
    return NV_OK;
}

NV_STATUS NV_API_CALL os_memcpy_from_user(void *destination, const void *source,
                                          NvU32 size) {
    return copy_in(destination, (uintptr_t)source, size);
}

NV_STATUS NV_API_CALL os_memcpy_to_user(void *destination, const void *source,
                                        NvU32 size) {
    return copy_out((uintptr_t)destination, source, size);
}

int nvkms_copyin(void *destination, NvU64 source, size_t size) {
    return copy_in(destination, source, size) == NV_OK ? 0 : -1;
}

int nvkms_copyout(NvU64 destination, const void *source, size_t size) {
    return copy_out(destination, source, size) == NV_OK ? 0 : -1;
}
