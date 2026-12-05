#define _GNU_SOURCE
#include "firmware.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <lkl.h>

static int copy_image(int root, const char *name) {
    char *path = NULL;
    if (asprintf(&path, "/lib/firmware/%s", name) < 0)
        return -ENOMEM;
    int result = 0;
    for (char *p = path + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = 0;
        long made = lkl_sys_mkdir(path, 0755);
        *p = '/';
        if (made < 0 && made != -LKL_EEXIST) {
            result = (int)made;
            goto out;
        }
    }

    int input = openat(root, name, O_RDONLY | O_CLOEXEC);
    if (input < 0) {
        result = -errno;
        goto out;
    }
    int output =
        (int)lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
    if (output < 0) {
        result = output;
    } else {
        char buffer[8192];
        ssize_t got;
        do {
            got = read(input, buffer, sizeof(buffer));
            if (got < 0 && errno == EINTR)
                continue;
            if (got < 0)
                result = -errno;
            for (ssize_t offset = 0; offset < got;) {
                long n = lkl_sys_write(output, buffer + offset,
                                       (size_t)(got - offset));
                if (n == -LKL_EINTR)
                    continue;
                if (n <= 0) {
                    result = n ? (int)n : -EIO;
                    break;
                }
                offset += n;
            }
        } while (got != 0 && result == 0);
        int closed = (int)lkl_sys_close(output);
        if (result == 0)
            result = closed;
        if (result < 0)
            (void)lkl_sys_unlink(path);
    }
    close(input);
out:
    free(path);
    return result;
}

int lcompat_stage_firmware(const char *directory, const char *manifest) {
    FILE *list = fopen(manifest, "r");
    if (!list)
        return -errno;
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int result = root < 0 ? -errno : 0;
    char *line = NULL;
    size_t capacity = 0;
    while (result == 0 && getline(&line, &capacity, list) >= 0) {
        line[strcspn(line, "\r\n")] = '\0';
        for (const char *p = line;;) {
            size_t len = strcspn(p, "/");
            if (!len || (len == 1 && *p == '.') ||
                (len == 2 && !memcmp(p, "..", 2))) {
                result = -EINVAL;
                break;
            }
            if (!p[len])
                break;
            p += len + 1;
        }
        if (result == 0)
            result = copy_image(root, line);
    }
    if (result == 0 && !feof(list))
        result = errno ? -errno : -EIO;
    free(line);
    if (root >= 0)
        close(root);
    fclose(list);
    return result;
}
