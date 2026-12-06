/* Character devices whose driver is a server on the bus (`aether/cdev.h`).
   The session is this library's; posix only owns the descriptor number. */

#ifndef AETHER_CDEV_GLIBC_H
#define AETHER_CDEV_GLIBC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Called once a device node is open; 0 when the descriptor is not a driver's
   or is now attached, else an errno and the caller closes it. */
int __aether_cdev_open(int descriptor, uint64_t device, uint32_t mode,
                       int flags) attribute_hidden;

bool __aether_cdev_known(int descriptor) attribute_hidden;

/* A request on a session; true when the descriptor has one. `result` is the
   driver's return value, or -errno. */
bool __aether_cdev_ioctl(int descriptor, unsigned long request, void *argument,
                         int64_t *result) attribute_hidden;
int64_t __aether_sync_file_ioctl(int fd, unsigned long request,
                                 void *argument) attribute_hidden;

/* Attach a descriptor opened before this program was (exec) or before fork. */
bool __aether_cdev_adopt(int descriptor) attribute_hidden;

bool __aether_cdev_write(int descriptor, const void *buffer, size_t size,
                         ssize_t *actual, int *error) attribute_hidden;
bool __aether_cdev_read(int descriptor, void *buffer, size_t size,
                        ssize_t *actual, int *error) attribute_hidden;
bool __aether_cdev_poll(int descriptor, int writing,
                        int *ready) attribute_hidden;
bool __aether_cdev_map(int descriptor, void *address, size_t length, int prot,
                       int flags, uint64_t offset, void **window,
                       int *error) attribute_hidden;

void __aether_cdev_close(int descriptor) attribute_hidden;
void __aether_cdev_dup(int descriptor, int copy) attribute_hidden;
/* The child of a fork holds none of the parent's handles. */
void __aether_cdev_fork_child(void) attribute_hidden;

#endif
