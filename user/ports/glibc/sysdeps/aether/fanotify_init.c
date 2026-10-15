/* `fanotify_init`: the system has no notification interface over a
   filesystem's events, so there is no descriptor to make. libmount is what
   asks -- to be told when a mount changes under it -- and a caller that is
   refused asks for the events some other way. */

#include <errno.h>
#include <stdint.h>

int fanotify_init(unsigned int flags, unsigned int event_f_flags) {
    (void)flags;
    (void)event_f_flags;
    __set_errno(ENOSYS);
    return -1;
}
