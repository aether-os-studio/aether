/* `setsockopt`, which is a value on its way to whatever is behind the
   descriptor.

   The value is the request's region and its length is the region's length,
   because that is the one number the request has left: the opcode's two are
   the level and the option, and the server is what decides what the bytes
   mean. Nothing here reads them -- an option this file has never heard of is
   one a driver has heard of, which is why the value travels as bytes.

   The region carries the value *to* the server and takes nothing back, so the
   mapping it grants is read-only. A writable mapping of memory that was shared
   for reading is refused by the kernel, and that refusal is what stops a
   `setsockopt` that looks answered from being one the server could write
   into. */

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <linux/filter.h>

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/types.h>

#include "aether-libc.h"
#include "aether-posix.h"

int __setsockopt(int fd, int level, int option, const void *value,
                 socklen_t length) {
    if (value == NULL)
        return __aether_finish(EFAULT);
    if (length == 0 || length > AETHER_POSIX_OPTION_MAX)
        return __aether_finish(EINVAL);

    /* sock_fprog contains a pointer in the caller's address space. Marshal
       the instructions rather than handing that pointer to the server. */
    if (level == SOL_SOCKET && option == SO_ATTACH_FILTER) {
        if (length != sizeof(struct sock_fprog))
            return __aether_finish(EINVAL);
        const struct sock_fprog *program = value;
        if (program->len == 0 || program->len > 4096 || program->filter == NULL)
            return __aether_finish(EINVAL);
        length = (socklen_t)(program->len * sizeof(struct sock_filter));
        value = program->filter;
    }
    size_t mapped = ((size_t)length + AETHER_PAGE_SIZE - 1) &
                    ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t memory =
        aether_memory_create(mapped, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return __aether_finish(__aether_errno((int)memory));
    int64_t window = aether_map_any(0, (uint64_t)memory, 0, mapped,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return __aether_finish(__aether_errno((int)window));
    }
    memcpy((void *)(uintptr_t)window, value, length);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_SETSOCKOPT,
                                           .arguments = {(uint64_t)(uint32_t)fd,
                                                         (uint64_t)level,
                                                         (uint64_t)option}};
    int error =
        __aether_posix_request(&control, (uint64_t)memory, length, NULL, NULL);
    (void)aether_unmap(0, (uint64_t)window, mapped);
    (void)aether_destroy_handle((uint64_t)memory);
    return __aether_finish(error);
}

libc_hidden_def(__setsockopt) weak_alias(__setsockopt, setsockopt);
