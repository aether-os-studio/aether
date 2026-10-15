/* `flock`, the lock a program puts on a whole file rather than on a region of
   one.

   What holds a lock is the file and not the descriptor -- another process can
   open the same file and ask the same question -- so only the server sees the
   whole of it, and the caller's own word for the operation is what travels.
   That is why `<sys/file.h>` and the protocol have to agree on the four bits,
   and why they are held against each other below rather than assumed equal.

   A conflict is EWOULDBLOCK whether or not the caller asked to wait: there is
   no queue for a lock here, so a caller that asked to wait is told to ask
   again rather than being held. See the deviation in `aether/posix.h`. */

#include <errno.h>
#include <sys/file.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

_Static_assert(LOCK_SH == AETHER_POSIX_LOCK_SH &&
                   LOCK_EX == AETHER_POSIX_LOCK_EX &&
                   LOCK_NB == AETHER_POSIX_LOCK_NB &&
                   LOCK_UN == AETHER_POSIX_LOCK_UN,
               "the two numberings of a lock are the same four bits");

int __flock(int descriptor, int operation) {
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EBADF);
    /* One of the three answers to the question has to be set, and `LOCK_NB` is
       a modifier on whichever it is. A caller that set none or several did not
       write an instruction this can carry out; Linux takes `LOCK_SH|LOCK_EX`
       as exclusive by the accident of which bit it tests first, and EINVAL
       says so instead of picking one. */
    if ((operation & ~(LOCK_SH | LOCK_EX | LOCK_NB | LOCK_UN)) != 0)
        return __aether_finish(EINVAL);
    int kind = operation & (LOCK_SH | LOCK_EX | LOCK_UN);
    if (kind != LOCK_SH && kind != LOCK_EX && kind != LOCK_UN)
        return __aether_finish(EINVAL);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FLOCK,
        .arguments = {(uint64_t)(uint32_t)descriptor, (uint64_t)operation}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}
libc_hidden_def(__flock) weak_alias(__flock, flock)
