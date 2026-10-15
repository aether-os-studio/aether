/* `setfsuid`, which on Linux names the identity a thread uses to reach a
   file -- a second identity, checked instead of the process's own, so that a
   program may open a file as one user while continuing to run as another.

   There is no second identity here. A program has the identity the server
   holds for it, every request that touches a file is made with that one, and
   there is nothing a call could change. So the call changes nothing, and it
   answers with the identity in force -- which is what Linux answers with
   too, its answer being the identity that was in force *before* the call. A
   program that saves the answer and puts it back is putting back the number
   it had; one that compares the answer against the id it asked for is told
   the truth about what its filesystem identity is. */

#include <sys/types.h>
#include <unistd.h>

int setfsuid(uid_t uid) {
    (void)uid;
    return (int)__getuid();
}
