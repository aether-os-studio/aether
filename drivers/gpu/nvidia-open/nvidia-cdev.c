#define _GNU_SOURCE
#include "nvidia-cdev.h"
#include <aether/cdev.h>
#include <lcompat/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <lkl.h>
#include <nv-chardev-numbers.h>
#include <nv_drm_common_ioctl.h>

static const struct lcompat_drm_sync_ioctl sync_ioctls[] = {
    {DRM_IOCTL_NVIDIA_SEMSURF_FENCE_CREATE,
     offsetof(struct drm_nvidia_semsurf_fence_create_params, fd), true},
    {DRM_IOCTL_NVIDIA_SYNCOBJ_GET_SYNCFD,
     offsetof(struct drm_nvidia_syncobj_get_syncfd_params, fd), true},
    {DRM_IOCTL_NVIDIA_SEMSURF_FENCE_WAIT,
     offsetof(struct drm_nvidia_semsurf_fence_wait_params, fd), false},
};

/* RM registers ranges of minors. Linux userspace obtains the actual GPU
 * minor from procfs and creates the device nodes with mknod. */
static char *read_text(const char *path, int *error) {
    int fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0) {
        *error = fd;
        return NULL;
    }
    char *data = NULL;
    size_t used = 0, capacity = 0;
    for (;;) {
        if (capacity - used < 2) {
            if (capacity > SIZE_MAX / 2) {
                *error = -EOVERFLOW;
                break;
            }
            size_t next = capacity ? capacity * 2 : 256;
            char *buf = realloc(data, next);
            if (!buf) {
                *error = -ENOMEM;
                break;
            }
            data = buf;
            capacity = next;
        }
        long n = lkl_sys_read(fd, data + used, capacity - used - 1);
        if (n <= 0) {
            *error = n;
            data[used] = 0;
            break;
        }
        used += n;
    }
    lkl_sys_close(fd);
    if (*error) {
        free(data);
        return NULL;
    }
    return data;
}

static int mount_fs(char *path, char *type) {
    int ret = lkl_sys_mkdir(path, 0755);
    if (ret && ret != -EEXIST)
        return ret;
    ret = lkl_sys_mount(type, path, type, 0, NULL);
    return ret == -EBUSY ? 0 : ret;
}

struct group {
    struct aether_cdev_node *nodes;
    size_t count;
};

static int add_node(struct group *group, const char *name, unsigned major,
                    unsigned minor, unsigned mode) {
    struct aether_cdev_node *entries =
        reallocarray(group->nodes, group->count + 1, sizeof(*entries));
    if (!entries)
        return -ENOMEM;
    group->nodes = entries;
    char path[sizeof("/dev/") + AETHER_CDEV_NAME_MAX];
    if (strlen(name) >= AETHER_CDEV_NAME_MAX)
        return -ENAMETOOLONG;
    snprintf(path, sizeof(path), "/dev/%s", name);
    int ret = lkl_sys_mknod(path, S_IFCHR | mode, makedev(major, minor));
    if (ret && ret != -EEXIST)
        return ret;
    struct aether_cdev_node *entry = &entries[group->count++];
    *entry = (struct aether_cdev_node){.major = major,
                                       .minor = minor,
                                       .mode = mode,
                                       .kind = AETHER_CDEV_KIND_CHAR};
    strcpy(entry->name, name);
    return 0;
}

static int gpu_nodes(struct group *group, unsigned major) {
    int ret;
    struct lkl_dir *dir = lkl_opendir("/proc/driver/nvidia/gpus", &ret);
    if (!dir)
        return ret;
    struct lkl_linux_dirent64 *entry;
    while ((entry = lkl_readdir(dir))) {
        if (entry->d_name[0] == '.')
            continue;
        char *path;
        if (asprintf(&path, "/proc/driver/nvidia/gpus/%s/information",
                     entry->d_name) < 0) {
            ret = -ENOMEM;
            break;
        }
        char *info = read_text(path, &ret);
        free(path);
        if (!info)
            break;
        unsigned minor;
        const char *line = strstr(info, "Device Minor:");
        if (!line || sscanf(line, "Device Minor: %u", &minor) != 1 ||
            minor > NV_MINOR_DEVICE_NUMBER_REGULAR_MAX)
            ret = -EINVAL;
        else {
            char name[AETHER_CDEV_NAME_MAX];
            snprintf(name, sizeof(name), "nvidia%u", minor);
            ret = add_node(group, name, major, minor, 0666);
        }
        free(info);
        if (ret)
            break;
    }
    if (!ret)
        ret = lkl_errdir(dir);
    lkl_closedir(dir);
    return ret;
}

int lcompat_nvidia_publish(aether_handle_t bus, struct lcompat_pci *pci,
                           size_t page_size, const char *slot) {
    lcompat_drm_set_sync_ioctls("nvidia-drm", sync_ioctls,
                                sizeof(sync_ioctls) / sizeof(sync_ioctls[0]));
    int ret = mount_fs("/proc", "proc");
    if (ret) {
        fprintf(stderr, "nvidia-open: %s: mount Linux procfs: %s\n", slot,
                strerror(-ret));
        return ret;
    }
    char *devices = read_text("/proc/devices", &ret);
    if (!devices) {
        fprintf(stderr, "nvidia-open: %s: read /proc/devices: %s\n", slot,
                strerror(-ret));
        return ret;
    }
    struct group rm = {0}, uvm = {0};
    char *rest = devices, *line;
    bool gpu = false;
    while (!ret && (line = strsep(&rest, "\n"))) {
        if (!strcmp(line, "Block devices:"))
            break;
        char *end;
        unsigned long major = strtoul(line, &end, 10);
        if (line == end || major > UINT32_MAX)
            continue;
        end += strspn(end, " \t");
        if (!strcmp(end, "nvidia")) {
            size_t before = rm.count;
            ret = gpu_nodes(&rm, major);
            gpu |= rm.count > before;
        } else if (!strcmp(end, "nvidiactl"))
            ret = add_node(&rm, end, major,
                           NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE, 0666);
        else if (!strcmp(end, "nvidia-modeset"))
            ret = add_node(&rm, end, major,
                           NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE, 0666);
        else if (!strcmp(end, "nvidia-uvm")) {
            /* The UVM userspace ABI uses consecutive primary and tools minors.
             */
            ret = add_node(&uvm, end, major, 0, 0666);
            if (!ret)
                ret = add_node(&uvm, "nvidia-uvm-tools", major, 1, 0660);
        }
    }
    free(devices);
    if (ret)
        fprintf(stderr, "nvidia-open: %s: enumerate NVIDIA device nodes: %s\n",
                slot, strerror(-ret));
    if (!ret && !gpu) {
        fprintf(stderr, "nvidia-open: %s: no GPU registered by RM\n", slot);
        ret = -ENODEV;
    }
    if (!ret) {
        ret =
            lcompat_cdev_publish(bus, pci, page_size, rm.nodes, rm.count, true);
        if (!ret)
            rm.nodes = NULL;
        else
            fprintf(stderr, "nvidia-open: %s: publish RM devices: %s\n", slot,
                    strerror(-ret));
    }
    if (!ret && uvm.count) {
        /* UVM can migrate pages after a fault. An Aether memory slice can
         * only represent PFNs that remain pinned throughout its lifetime. */
        ret = lcompat_cdev_publish(bus, pci, page_size, uvm.nodes, uvm.count,
                                   false);
        if (!ret)
            uvm.nodes = NULL;
        else
            fprintf(stderr, "nvidia-open: %s: publish UVM devices: %s\n", slot,
                    strerror(-ret));
    }
    free(rm.nodes);
    free(uvm.nodes);
    return ret;
}
