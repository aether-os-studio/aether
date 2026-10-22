/* Regular files queue bounded advisory I/O. Block-node reads retain their
   explicit offsets; neither path changes the open file description's position.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

ssize_t __readahead(int fd, off64_t offset, size_t count) {
    struct stat info;
    int error = __aether_fd_stat(fd, &info);
    if (error != 0)
        return __aether_finish(error);
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)fd, &snapshot);
    if (error != 0)
        return __aether_finish(error);
    if ((snapshot.status_flags & AETHER_POSIX_READ) == 0)
        return __aether_finish(EBADF);
    if (!S_ISREG(info.st_mode) && !S_ISBLK(info.st_mode))
        return __aether_finish(EINVAL);
    if (offset < 0)
        return __aether_finish(EINVAL);
    if (count == 0 || offset >= info.st_size)
        return 0;
    uint64_t remaining = (uint64_t)(info.st_size - offset);
    if (remaining > count)
        remaining = count;

    if (S_ISREG(info.st_mode)) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_FD_READAHEAD,
            .arguments = {(uint64_t)(uint32_t)fd, snapshot.object, remaining,
                          (uint64_t)offset}};
        error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        return error == 0 ? 0 : __aether_finish(error);
    }

    void *address;
    size_t capacity;
    error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return __aether_finish(error);
    while (remaining != 0) {
        size_t chunk = remaining > AETHER_POSIX_TRANSFER_MAX
                           ? AETHER_POSIX_TRANSFER_MAX
                           : (size_t)remaining;
        if (chunk > capacity)
            chunk = capacity;
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_FD_READ_DATA,
            .arguments = {(uint64_t)(uint32_t)fd, snapshot.object, chunk,
                          (uint64_t)offset}};
        error = __aether_posix_request(&control, __aether_scratch_memory(),
                                       capacity, NULL, NULL);
        if (error != 0)
            return __aether_finish(error);
        size_t actual = (size_t)control.arguments[0];
        if (actual > chunk)
            return __aether_finish(EPROTO);
        if (actual < chunk)
            break;
        remaining -= actual;
        offset += actual;
    }
    return 0;
}
weak_alias(__readahead, readahead)
