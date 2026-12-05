#define _GNU_SOURCE
#include "host-firmware.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <lkl_host.h>

static int open_firmware(const char *path, unsigned long *size) {
    const char prefix[] = "/lib/firmware/";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0)
        return -ENOENT;
    const char *name = path + sizeof(prefix) - 1;
    for (const char *p = name; *p;) {
        size_t length = strcspn(p, "/");
        if (!length || (length == 2 && !memcmp(p, "..", 2)))
            return -EINVAL;
        p += length;
        if (*p)
            ++p;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat status;
    int error = fstat(fd, &status) < 0 ? errno : 0;
    if (!error && (!S_ISREG(status.st_mode) || status.st_size <= 0))
        error = EINVAL;
    if (error) {
        close(fd);
        return -error;
    }
    *size = (unsigned long)status.st_size;
    return fd;
}

static long read_firmware(int fd, unsigned long offset, void *data,
                          unsigned long size) {
    ssize_t n;
    do {
        n = pread(fd, data, size, (off_t)offset);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? -errno : n;
}

static void close_firmware(int fd) { (void)close(fd); }

void lcompat_firmware_host(struct lkl_host_operations *operations) {
    static struct lkl_firmware_ops firmware = {
        .open = open_firmware, .read = read_firmware, .close = close_firmware};
    operations->firmware_ops = &firmware;
}
