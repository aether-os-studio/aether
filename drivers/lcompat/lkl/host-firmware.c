#include "host-firmware.h"
#include "native.h"
#include <aether/lock.h>
#include <aether/string.h>
#include <errno.h>
#include <lkl_host.h>
#include <linux/stat.h>

static struct aether_archive firmware;
static struct ulock files_lock = ULOCK_INITIALIZER;
static struct aether_archive_entry files[32];

static int open_firmware(const char *path, unsigned long *size) {
    const char prefix[] = "/lib/firmware/";
    if (strlen(path) < sizeof(prefix) ||
        memcmp(path, prefix, sizeof(prefix) - 1))
        return -ENOENT;
    struct aether_archive_entry entry;
    int result = aether_archive_find(&firmware, path + 1, &entry);
    const char *name = path + sizeof(prefix) - 1;
    /* Debian's top-level iwlwifi entries alias this canonical directory. */
    if ((result || S_ISLNK(entry.mode)) && strlen(name) >= sizeof("iwlwifi-") &&
        !memcmp(name, "iwlwifi-", sizeof("iwlwifi-") - 1)) {
        char canonical[256];
        int length = usnprintf(canonical, sizeof(canonical),
                               "lib/firmware/intel/iwlwifi/%s", name);
        if (length < 0 || (size_t)length >= sizeof(canonical))
            return -ENAMETOOLONG;
        result = aether_archive_find(&firmware, canonical, &entry);
    }
    if (result || !S_ISREG(entry.mode) || !entry.size)
        return -ENOENT;
    int fd = -EMFILE;
    ulock_lock(&files_lock);
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        if (!files[i].data) {
            files[i] = entry;
            *size = entry.size;
            fd = (int)i;
            break;
        }
    }
    ulock_unlock(&files_lock);
    return fd;
}

static long read_firmware(int fd, unsigned long offset, void *data,
                          unsigned long size) {
    if (fd < 0 || (size_t)fd >= sizeof(files) / sizeof(*files))
        return -EBADF;
    ulock_lock(&files_lock);
    struct aether_archive_entry entry = files[fd];
    ulock_unlock(&files_lock);
    if (!entry.data)
        return -EBADF;
    if (offset >= entry.size)
        return 0;
    if (size > entry.size - offset)
        size = entry.size - offset;
    memcpy(data, entry.data + offset, size);
    return (long)size;
}

static void close_firmware(int fd) {
    ulock_lock(&files_lock);
    files[fd] = (struct aether_archive_entry){0};
    ulock_unlock(&files_lock);
}

int lcompat_firmware_host(const struct aether_bootstrap *boot,
                          struct lkl_host_operations *operations) {
    static struct lkl_firmware_ops callbacks = {
        .open = open_firmware, .read = read_firmware, .close = close_firmware};
    int result = lcompat_archive_open(boot, &firmware);
    if (!result)
        operations->firmware_ops = &callbacks;
    return result;
}

void lcompat_firmware_host_close(void) {
    lcompat_archive_close(&firmware);
    firmware = (struct aether_archive){0};
}
