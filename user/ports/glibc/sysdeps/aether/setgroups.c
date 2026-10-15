/* `setgroups`, the writing half of `getgroups.c`: the list travels in the
   request's region the same way, and whether the caller may change the list
   at all is the server's decision -- being in a group is not the permission,
   the list is. */

#include <errno.h>
#include <grp.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

#include <string.h>

#include <aether/posix.h>

int setgroups(size_t count, const gid_t *list) {
    if (count > 0 && list == NULL)
        return __aether_finish(EINVAL);
    if (count > AETHER_POSIX_GROUPS_LIMIT)
        return __aether_finish(EINVAL);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GROUPS,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET, (uint64_t)count}};
    if (count == 0) {
        int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        return error == 0 ? 0 : __aether_finish(error);
    }

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return __aether_finish(error);
    size_t bytes = count * sizeof(uint32_t);
    if (bytes > capacity)
        return __aether_finish(EINVAL);
    memcpy(address, list, bytes);
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   capacity, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
libc_hidden_def(setgroups)
