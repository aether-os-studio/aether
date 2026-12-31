#include "vk_loader_platform.h"
#include <vulkan/vk_icd.h>

extern PFN_vkVoidFunction sw_icdGetInstanceProcAddr(VkInstance, const char *);
extern PFN_vkVoidFunction sw_icdGetPhysicalDeviceProcAddr(VkInstance,
                                                          const char *);
extern VkResult sw_icdNegotiateLoaderICDInterfaceVersion(uint32_t *);

struct driver {
    const char *path;
    PFN_vk_icdGetInstanceProcAddr instance;
    PFN_vk_icdGetPhysicalDeviceProcAddr physical;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate;
};

/* Aether resolves shared libraries at program creation. Only expose the
 * loader/ICD ABI of each linked provider to the upstream manifest scanner. */
static struct driver drivers[] = {
    {"/lib/libvulkan_virtio.so", vk_icdGetInstanceProcAddr,
     vk_icdGetPhysicalDeviceProcAddr, vk_icdNegotiateLoaderICDInterfaceVersion},
    {"/lib/libvulkan_swiftshader.so", sw_icdGetInstanceProcAddr,
     sw_icdGetPhysicalDeviceProcAddr,
     sw_icdNegotiateLoaderICDInterfaceVersion}};

loader_platform_dl_handle
loader_platform_open_library(const struct loader_instance *inst,
                             const char *path, bool *oom) {
    for (size_t i = 0; i < sizeof(drivers) / sizeof(*drivers); ++i)
        if (!strcmp(drivers[i].path, path))
            return &drivers[i];
    return NULL;
}

void loader_platform_close_library(loader_platform_dl_handle library) {}

void *loader_platform_get_proc_address(loader_platform_dl_handle library,
                                       const char *name) {
    struct driver *driver = library;
    if (!strcmp(name, "vk_icdGetInstanceProcAddr"))
        return driver->instance;
    if (!strcmp(name, "vk_icdGetPhysicalDeviceProcAddr"))
        return driver->physical;
    if (!strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion"))
        return driver->negotiate;
    return NULL;
}

const char *loader_platform_open_library_error(const char *path) {
    return "Vulkan driver is not linked";
}

const char *loader_platform_get_proc_address_error(const char *name) {
    return "unknown ICD interface function";
}

const char *loader_platform_driver_path(void *library) {
    return library ? ((struct driver *)library)->path : NULL;
}
