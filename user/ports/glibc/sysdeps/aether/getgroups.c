/* `getgroups`, the supplementary list -- the one part of the identity that is
   a list and therefore the one part that does not fit in a request's
   arguments.

   The count is a question of its own: `getgroups(0, NULL)` is how a program
   finds out how much room it needs, so the count comes back whichever way the
   caller asked and the list is written only when there was room named for it.

   The list is the caller's buffer and the server writes it, which means the
   bytes have to travel through a region both sides can see -- the scratch
   region this library keeps for exactly that, the same one the file transfers
   use. A caller that offered more room than the region has is given as much
   of the list as the region holds: the groups are bounded by
   `AETHER_POSIX_GROUPS_LIMIT` on the server, so a buffer the size of Linux's
   `NGROUPS_MAX` is a caller with room to spare rather than a caller this
   refuses -- and one that asked for room it does not have room for is
   `EINVAL`, which is what Linux answers. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

#include <string.h>

#include <aether/posix.h>

int __getgroups(int size, gid_t *list) {
    if (size < 0 || (size > 0 && list == NULL))
        return __aether_finish(EINVAL);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GROUPS,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET, (uint64_t)size}};
    if (size == 0) {
        int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        return error != 0 ? __aether_finish(error) : (int)control.arguments[1];
    }

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return __aether_finish(error);
    /* The room the request names is bounded by the region that carries the
       list, and never by the caller's buffer: a caller with room to spare is
       asking a question, not making a claim. */
    if ((size_t)size > capacity / sizeof(uint32_t))
        size = (int)(capacity / sizeof(uint32_t));
    control.arguments[1] = (uint64_t)size;
    error = __aether_posix_request(&control, __aether_scratch_memory(),
                                   capacity, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    int count = (int)control.arguments[1];
    /* The reply's count is the whole list, which may be longer than the room
       this call had. What was written is the part that fit. */
    if (count > size)
        count = size;
    memcpy(list, address, (size_t)count * sizeof(uint32_t));
    return (int)control.arguments[1];
}
weak_alias(__getgroups, getgroups)
