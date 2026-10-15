/* `sync_file_range`, which asks for part of a file to be written out.

   Linux's call is a hint about a range: it does not flush the file's
   metadata, and the kernel is free to write more or less than it was asked
   about. What this port does with it is the whole file, which is what
   `fsync` beside this file does -- more than was asked for, and never less,
   which is the direction a caller can be surprised by only pleasantly.

   The two flags that are not a request to write (`SYNC_FILE_RANGE_WAIT_*`)
   are accepted: a caller that only wants to wait is a caller that will find
   the work already done. An unknown bit is `EINVAL`, which is Linux's answer
   for the same reason -- it is a caller that meant something. */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

int sync_file_range(int fd, __off64_t offset, __off64_t count,
                    unsigned int flags) {
    (void)offset;
    (void)count;
    if ((flags &
         ~(unsigned int)(SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                         SYNC_FILE_RANGE_WAIT_AFTER)) != 0)
        return __aether_finish(EINVAL);
    if (fd < 0)
        return __aether_finish(EBADF);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FSYNC,
        .arguments = {(uint64_t)(uint32_t)fd}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
