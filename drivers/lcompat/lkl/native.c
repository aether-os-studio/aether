#include "native.h"
#include <aether/exec.h>
#include <aether/ipc.h>
#include <aether/process.h>
#include <aether/syscall.h>
#include <errno.h>

void lcompat_log(const char *format, ...) {
    char text[256];
    va_list args;
    va_start(args, format);
    int length = uvsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (length > 0) {
        size_t used =
            (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1;
        if (text[used - 1] == '\n')
            --used;
        (void)aether_log_print(AETHER_LOG_INFO, text, used);
    }
}

int lcompat_errno(int64_t status) {
    switch (status) {
    case AETHER_OK:
        return 0;
    case AETHER_INVALID:
        return -EINVAL;
    case AETHER_NO_MEMORY:
        return -ENOMEM;
    case AETHER_DENIED:
        return -EACCES;
    case AETHER_NOT_FOUND:
        return -ENODEV;
    case AETHER_BUSY:
        return -EBUSY;
    case AETHER_CLOSED:
        return -ENODEV;
    case AETHER_LIMIT:
        return -ENOSPC;
    case AETHER_NOT_SUPPORTED:
        return -ENOTSUP;
    case AETHER_TIMED_OUT:
        return -ETIMEDOUT;
    case AETHER_INTERRUPTED:
        return -EINTR;
    default:
        return -EIO;
    }
}

void lcompat_delay(uint64_t ns) {
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    (void)aether_wait_queues(NULL, 0, now + ns);
}

bool lcompat_decimal(const char *text, const char **end, uint32_t *value) {
    uint32_t result = 0;
    const char *p = text;
    while (*p >= '0' && *p <= '9') {
        uint32_t digit = (uint32_t)(*p++ - '0');
        if (result > (UINT32_MAX - digit) / 10U)
            return false;
        result = result * 10U + digit;
    }
    *end = p;
    *value = result;
    return p != text;
}

static size_t archive_length(size_t bytes) {
    return (bytes + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
}

int lcompat_archive_open(const struct aether_bootstrap *boot,
                         struct aether_archive *archive) {
    if (!boot->initramfs || !boot->initramfs_size ||
        boot->initramfs_size > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return -EINVAL;
    size_t size = (size_t)boot->initramfs_size;
    int64_t address = aether_map_any(0, boot->initramfs, 0,
                                     archive_length(size), AETHER_PROT_READ);
    if (address < 0)
        return lcompat_errno(address);
    int result = aether_archive_open(archive, (void *)(uintptr_t)address, size);
    if (result != AETHER_OK)
        (void)aether_unmap(0, (uintptr_t)address, archive_length(size));
    return lcompat_errno(result);
}

void lcompat_archive_close(const struct aether_archive *archive) {
    if (archive->data)
        (void)aether_unmap(0, (uintptr_t)archive->data,
                           archive_length(archive->size));
}

/* modpost's PCI and USB aliases use literals, '?' and '*'. */
static bool matches(const char *text, const char *pattern) {
    const char *star = NULL, *skip = NULL;
    while (*text) {
        if (*pattern == '*') {
            star = ++pattern;
            skip = text;
        } else if (*pattern == *text || *pattern == '?') {
            ++pattern;
            ++text;
        } else if (star) {
            pattern = star;
            text = ++skip;
        } else {
            return false;
        }
    }
    while (*pattern == '*')
        ++pattern;
    return !*pattern;
}

bool lcompat_matches(const char *text, const char *const *aliases) {
    for (; *aliases; ++aliases)
        if (matches(text, *aliases))
            return true;
    return false;
}

int lcompat_spawn(const struct aether_bootstrap *boot,
                  const struct aether_archive *archive, const char *path,
                  const char *device, aether_handle_t *child) {
    const char *arguments[] = {path, device};
    int64_t handle = aether_process_spawn(
        archive, path,
        &(const struct aether_spawn_options){
            .argument_count = sizeof(arguments) / sizeof(*arguments),
            .argv = arguments,
            .abi = AETHER_EXEC_NATIVE,
            .archive = boot->initramfs,
            .image_memory = boot->initramfs,
            .devices = boot->devices,
            .management = boot->management,
            .reserved = AETHER_SPAWN_SERVICE,
            .endpoint = boot->endpoint,
            .endpoint_rights = AETHER_RIGHT_WRITE | AETHER_RIGHT_TRANSFER |
                               AETHER_RIGHT_DUPLICATE});
    if (handle < 0)
        return lcompat_errno(handle);
    *child = (aether_handle_t)handle;
    return 0;
}
