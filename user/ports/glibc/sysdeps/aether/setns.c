/* `setns`, which is `unshare`'s other half and absent for the same reason.

   Where `unshare` makes a program a namespace of its own, this one puts it into
   a namespace someone else already has -- the descriptor names a running
   namespace, and after the call the program sees that one's mount table or
   process ids or network. Both are about the same object, and this system has
   none: one mount table and one process table, shared by everything, with no
   operation that divides them and so nothing for a descriptor to name.

   Refused rather than answered, for the reason `unshare.c` sets out at length:
   a program that believed it had joined another namespace would act on a view
   it does not have. `ENOSYS`, because the facility is what is missing and not
   the argument. */

#include <errno.h>
#include <sched.h>

int __setns(int fd, int nstype) {
    (void)fd;
    (void)nstype;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__setns) weak_alias(__setns, setns);
