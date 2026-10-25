#include <errno.h>
#include <intprops.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/sendfile.h>

ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count) {
    off64_t position = offset == NULL ? 0 : *offset;
    if (offset != NULL && sizeof(off_t) < sizeof(off64_t) && position >= 0 &&
        count > (uint64_t)(TYPE_MAXIMUM(off_t) - position)) {
        count = TYPE_MAXIMUM(off_t) - position;
        if (count == 0) {
            __set_errno(EOVERFLOW);
            return -1;
        }
    }
    ssize_t result =
        __sendfile64(out_fd, in_fd, offset == NULL ? NULL : &position, count);
    if (result >= 0 && offset != NULL)
        *offset = (off_t)position;
    return result;
}
