#pragma once
#include <aether/types.h>
#include <stddef.h>
#include <stdbool.h>

struct lcompat_pci;
struct lkl_host_operations;
struct lcompat_drm_sync_ioctl {
    unsigned long request;
    size_t fd_offset;
    bool export_fd;
};
/* Configure the driver's private sync-file ioctls before serving DRM nodes.
 * The driver name and table must outlive the service. */
void lcompat_drm_set_sync_ioctls(const char *driver,
                                 const struct lcompat_drm_sync_ioctl *ioctls,
                                 size_t count);
void lcompat_drm_uaccess(struct lkl_host_operations *operations);
int lcompat_drm_serve(aether_handle_t bus, struct lcompat_pci *pci,
                      size_t page_size);

struct aether_cdev_node;
int lcompat_cdev_publish(aether_handle_t bus, struct lcompat_pci *pci,
                         size_t page_size, struct aether_cdev_node *entries,
                         size_t count, bool stable_mappings);
