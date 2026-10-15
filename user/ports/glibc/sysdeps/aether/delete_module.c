/* `delete_module`: nothing is loaded into this kernel at run time, so there
   is nothing to remove. libkmod asks, and a caller that is refused reports
   the module as not loaded -- which is the truth. */

#include <errno.h>

int delete_module(const char *name, unsigned int flags) {
    (void)name;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
