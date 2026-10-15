/* Aether supports switch_root through mount moves and chroot, but has no
   operation that exchanges the old and new root mounts. */
#include <errno.h>

int pivot_root(const char *new_root, const char *put_old) {
    (void)new_root;
    (void)put_old;
    __set_errno(ENOSYS);
    return -1;
}
