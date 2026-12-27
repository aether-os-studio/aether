#include "firmware.h"
#include "native.h"
#include <aether/string.h>
#include <errno.h>
#include <lkl.h>
#include <linux/stat.h>

static int copy_image(const struct aether_archive *archive, char *path) {
    struct aether_archive_entry image;
    int result = aether_archive_find(archive, path + 1, &image);
    if (result || !S_ISREG(image.mode))
        return -ENOENT;
    for (char *p = path + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = 0;
        long made = lkl_sys_mkdir(path, 0755);
        *p = '/';
        if (made < 0 && made != -LKL_EEXIST)
            return (int)made;
    }
    int fd =
        (int)lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
    if (fd < 0)
        return fd;
    size_t written = 0;
    while (written < image.size) {
        long n = lkl_sys_write(fd, (const char *)image.data + written,
                               image.size - written);
        if (n == -LKL_EINTR)
            continue;
        if (n <= 0) {
            result = n ? (int)n : -EIO;
            break;
        }
        written += (size_t)n;
    }
    int closed = (int)lkl_sys_close(fd);
    if (!result)
        result = closed;
    if (result)
        (void)lkl_sys_unlink(path);
    return result;
}

static bool valid_name(const char *name) {
    while (*name) {
        size_t length = 0;
        while (name[length] && name[length] != '/')
            ++length;
        if (!length || (length == 1 && *name == '.') ||
            (length == 2 && !memcmp(name, "..", 2)))
            return false;
        name += length;
        if (!*name)
            return true;
        ++name;
    }
    return false;
}

int lcompat_stage_firmware(const struct aether_bootstrap *boot,
                           const char *manifest) {
    struct aether_archive archive = {0};
    int result = lcompat_archive_open(boot, &archive);
    if (result)
        return result;
    struct aether_archive_entry list;
    result = aether_archive_find(&archive, manifest, &list);
    if (result || !S_ISREG(list.mode) || !list.size) {
        result = -ENOENT;
        goto out;
    }
    const char prefix[] = "/lib/firmware/";
    for (size_t offset = 0; offset < list.size;) {
        char path[256];
        size_t start = offset;
        while (offset < list.size && list.data[offset] != '\n')
            ++offset;
        size_t length = offset - start;
        if (offset < list.size)
            ++offset;
        if (!length || length > sizeof(path) - sizeof(prefix)) {
            result = -EINVAL;
            break;
        }
        memcpy(path, prefix, sizeof(prefix) - 1);
        char *name = path + sizeof(prefix) - 1;
        memcpy(name, list.data + start, length);
        name[length] = 0;
        if (strlen(name) != length || !valid_name(name)) {
            result = -EINVAL;
            break;
        }
        result = copy_image(&archive, path);
        if (result)
            break;
    }
out:
    lcompat_archive_close(&archive);
    return result;
}
