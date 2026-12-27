#include "nvidia-cdev.h"
#include <aether/cdev.h>
#include <lcompat/drm.h>
#include <lcompat/native.h>
#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <linux/stat.h>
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
            char *buf = urealloc(data, next);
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
        ufree(data);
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
        urealloc(group->nodes, (group->count + 1) * sizeof(*entries));
    if (!entries)
        return -ENOMEM;
    group->nodes = entries;
    char path[sizeof("/dev/") + AETHER_CDEV_NAME_MAX];
    if (strlen(name) >= AETHER_CDEV_NAME_MAX)
        return -ENAMETOOLONG;
    usnprintf(path, sizeof(path), "/dev/%s", name);
    int ret =
        lkl_sys_mknod(path, S_IFCHR | mode,
                      (minor & 255U) | (major << 8) | ((minor & ~255U) << 12));
    if (ret && ret != -EEXIST)
        return ret;
    struct aether_cdev_node *entry = &entries[group->count++];
    *entry = (struct aether_cdev_node){.major = major,
                                       .minor = minor,
                                       .mode = mode,
                                       .kind = AETHER_CDEV_KIND_CHAR};
    memcpy(entry->name, name, strlen(name) + 1);
    return 0;
}

static char *next_line(char **rest) {
    char *start = *rest;
    if (!start)
        return NULL;
    char *end = start;
    while (*end && *end != '\n')
        ++end;
    *rest = *end ? end + 1 : NULL;
    *end = 0;
    return start;
}

static const char *skip_space(const char *text) {
    while (*text == ' ' || *text == '\t')
        ++text;
    return text;
}

static bool same(const char *text, const char *value) {
    size_t length = strlen(value);
    return strlen(text) == length && !memcmp(text, value, length);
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
        char path[sizeof("/proc/driver/nvidia/gpus//information") + 32];
        int length =
            usnprintf(path, sizeof(path),
                      "/proc/driver/nvidia/gpus/%s/information", entry->d_name);
        if (length < 0 || (size_t)length >= sizeof(path)) {
            ret = -ENAMETOOLONG;
            break;
        }
        char *info = read_text(path, &ret);
        if (!info)
            break;
        const char prefix[] = "Device Minor:";
        char *rest = info, *line;
        uint32_t minor = UINT32_MAX;
        while ((line = next_line(&rest))) {
            if (strlen(line) < sizeof(prefix) - 1 ||
                memcmp(line, prefix, sizeof(prefix) - 1))
                continue;
            const char *end;
            (void)lcompat_decimal(skip_space(line + sizeof(prefix) - 1), &end,
                                  &minor);
            break;
        }
        if (minor > NV_MINOR_DEVICE_NUMBER_REGULAR_MAX)
            ret = -EINVAL;
        else {
            char name[AETHER_CDEV_NAME_MAX];
            usnprintf(name, sizeof(name), "nvidia%u", minor);
            ret = add_node(group, name, major, minor, 0666);
        }
        ufree(info);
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
        lcompat_log("nvidia-open: %s: mount Linux procfs: %d\n", slot, ret);
        return ret;
    }
    char *devices = read_text("/proc/devices", &ret);
    if (!devices) {
        lcompat_log("nvidia-open: %s: read /proc/devices: %d\n", slot, ret);
        return ret;
    }
    struct group rm = {0}, uvm = {0};
    char *rest = devices, *line;
    bool gpu = false;
    while (!ret && (line = next_line(&rest))) {
        if (same(line, "Block devices:"))
            break;
        const char *end;
        uint32_t major;
        if (!lcompat_decimal(skip_space(line), &end, &major) || major > 4095)
            continue;
        end = skip_space(end);
        if (same(end, "nvidia")) {
            size_t before = rm.count;
            ret = gpu_nodes(&rm, major);
            gpu |= rm.count > before;
        } else if (same(end, "nvidiactl"))
            ret = add_node(&rm, end, major,
                           NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE, 0666);
        else if (same(end, "nvidia-modeset"))
            ret = add_node(&rm, end, major,
                           NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE, 0666);
        else if (same(end, "nvidia-uvm")) {
            /* The UVM userspace ABI uses consecutive primary and tools minors.
             */
            ret = add_node(&uvm, end, major, 0, 0666);
            if (!ret)
                ret = add_node(&uvm, "nvidia-uvm-tools", major, 1, 0660);
        }
    }
    ufree(devices);
    if (ret)
        lcompat_log("nvidia-open: %s: enumerate NVIDIA device nodes: %d\n",
                    slot, ret);
    if (!ret && !gpu) {
        lcompat_log("nvidia-open: %s: no GPU registered by RM\n", slot);
        ret = -ENODEV;
    }
    if (!ret) {
        ret =
            lcompat_cdev_publish(bus, pci, page_size, rm.nodes, rm.count, true);
        if (!ret)
            rm.nodes = NULL;
        else
            lcompat_log("nvidia-open: %s: publish RM devices: %d\n", slot, ret);
    }
    if (!ret && uvm.count) {
        /* UVM can migrate pages after a fault. An Aether memory slice can
         * only represent PFNs that remain pinned throughout its lifetime. */
        ret = lcompat_cdev_publish(bus, pci, page_size, uvm.nodes, uvm.count,
                                   false);
        if (!ret)
            uvm.nodes = NULL;
        else
            lcompat_log("nvidia-open: %s: publish UVM devices: %d\n", slot,
                        ret);
    }
    ufree(rm.nodes);
    ufree(uvm.nodes);
    return ret;
}
