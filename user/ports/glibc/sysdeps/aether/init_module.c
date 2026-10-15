/* `init_module`, the loading half of the call above: the drivers and
   servers of this system are programs the boot starts, and there is no
   image a caller could add to the kernel. */

#include <errno.h>

int init_module(void *module_image, unsigned long length,
                const char *parameters) {
    (void)module_image;
    (void)length;
    (void)parameters;
    __set_errno(ENOSYS);
    return -1;
}
