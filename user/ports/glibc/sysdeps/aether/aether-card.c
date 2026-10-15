/* The port's end of `drivers/libdrmdrv`.

   A card node is a device whose requests are answered in the caller's own
   address space, because a DRM request names the caller's arrays and strings
   by pointer. So the answer is made here rather than by the server, and the
   library that makes it is in libc -- the one thing that is in every program's
   address space whether or not the program has a display.

   A descriptor is a card when its device number says so, and that is read from
   the descriptor only when it has to be: the library keeps its own table, so
   everything after a card's first request is a lookup. */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>

#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <drmdrv.h>
#include <drmioctl.h>

#include "aether-card.h"
#include "aether-libc.h"
#include "aether-posix.h"

/* `drivers/libdrmdrv` finds the display service through the bootstrap the
   program was started with. This system's own start code stores it in a global
   while starting; the port's entry point is glibc's, which stores nothing, so
   the same record is read out of the auxiliary vector instead. It is written
   into that global because the library asks for it by that name, and written
   once because the record cannot change while the program runs. */
static void bootstrap_remember(void) {
    if (aether_entry_bootstrap_value != NULL)
        return;
    aether_entry_bootstrap_value =
        (const struct aether_bootstrap *)(uintptr_t)getauxval(
            AETHER_AT_BOOTSTRAP);
}

/* The library's codes as errno. The ones that differ from the port's general
   table are the ones a device answers with: a request the card does not have
   is ENOTTY rather than ENOSYS, a flip still in flight is EBUSY, and a card
   this program has run out of room for is EMFILE. */
static int card_errno(int status) {
    switch (status) {
    case AETHER_INVALID:
    case AETHER_WRONG_TYPE:
        return EINVAL;
    case AETHER_BAD_HANDLE:
    case AETHER_CLOSED:
        return EBADF;
    case AETHER_DENIED:
        return EACCES;
    case AETHER_NOT_FOUND:
        return ENOENT;
    case AETHER_BUSY:
        return EBUSY;
    case AETHER_LIMIT:
        return EMFILE;
    case AETHER_NOT_SUPPORTED:
        return ENOTTY;
    default:
        return __aether_errno(status);
    }
}

bool __aether_card_known(int descriptor) {
    if (descriptor < 0)
        return false;
    bool pending = false;
    return drmdrv_card_pending(descriptor, &pending) == AETHER_OK;
}

bool __aether_card_number(int descriptor, uint32_t *number) {
    if (descriptor < 0 || number == NULL)
        return false;
    struct stat status;
    if (__fstat(descriptor, &status) != 0)
        return false;
    if (major(status.st_rdev) != (int)AETHER_MAJOR_DRM)
        return false;
    *number = (uint32_t)minor(status.st_rdev);
    return true;
}

int __aether_card_ioctl(int descriptor, uint32_t number, unsigned long request,
                        void *argument) {
    bootstrap_remember();
    if (request == DRM_IOCTL_PRIME_HANDLE_TO_FD) {
        struct drm_prime_handle *prime = argument;
        if (prime == NULL)
            return EFAULT;
        if ((prime->flags & ~(uint32_t)(O_CLOEXEC | O_RDWR)) != 0)
            return EINVAL;
        aether_handle_t memory = 0;
        uint64_t size = 0;
        int status = drmdrv_card_buffer_memory(descriptor, number,
                                               prime->handle, &memory, &size);
        if (status != AETHER_OK)
            return card_errno(status);
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_MEMFD_ADOPT,
            .arguments = {AETHER_POSIX_MFD_DMABUF |
                              ((prime->flags & O_CLOEXEC) != 0
                                   ? AETHER_POSIX_MFD_CLOEXEC
                                   : 0),
                          number}};
        int error = __aether_posix_request(&control, memory, size, NULL, NULL);
        if (error != 0)
            return error;
        if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
            return EPROTO;
        prime->fd = (int32_t)control.arguments[0];
        return 0;
    }
    if (request == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
        struct drm_prime_handle *prime = argument;
        if (prime == NULL)
            return EFAULT;
        aether_handle_t memory = 0;
        uint64_t used = 0, capacity = 0;
        int error = __aether_memfd_memory(prime->fd, &memory, &used, &capacity);
        if (error != 0)
            return error;
        int status = drmdrv_card_buffer_import(descriptor, number, memory, used,
                                               &prime->handle);
        /* On success the imported buffer owns this handle. */
        if (status != AETHER_OK)
            (void)aether_destroy_handle(memory);
        return card_errno(status);
    }
    int status = drmdrv_card_ioctl(descriptor, number, request, argument);
    /* A recognized optional facility is unsupported, allowing libdrm users
       to reopen the render node. ENOTTY is reserved for unknown requests. */
    if (request == DRM_IOCTL_MODE_CREATE_LEASE &&
        status == AETHER_NOT_SUPPORTED)
        return EOPNOTSUPP;
    return card_errno(status);
}

bool __aether_card_read(int descriptor, void *buffer, size_t size,
                        ssize_t *actual, int *error) {
    /* Whether a read waits for the next flip or is told there is not one yet is
       the descriptor's own setting, which is where the library reads it from
       too -- so this is the same question asked once on this side. */
    bool wait = true;
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state(descriptor, &snapshot) == 0)
        wait = (snapshot.status_flags & AETHER_POSIX_NONBLOCK) == 0;

    size_t moved = 0;
    int status = drmdrv_card_read(descriptor, buffer, size, wait, &moved);
    if (status == AETHER_NOT_FOUND)
        return false;
    *actual = (ssize_t)moved;
    *error = status == AETHER_OK     ? 0
             : status == AETHER_BUSY ? EAGAIN
                                     : card_errno(status);
    return true;
}

bool __aether_card_poll(int descriptor, int writing, int *ready) {
    bool pending = false;
    if (drmdrv_card_pending(descriptor, &pending) != AETHER_OK)
        return false;
    /* Nothing is written to a card: a request is an ioctl, not a write. */
    *ready = !writing && pending;
    return true;
}

void __aether_card_close(int descriptor) {
    (void)drmdrv_card_close(descriptor);
}

void __aether_card_dup(int descriptor, int copy) {
    /* A dup may precede the first ioctl. Establish its shared connection
       before either alias starts allocating GEM handles or reading events. */
    if (!__aether_card_known(descriptor)) {
        uint32_t number;
        if (!__aether_card_number(descriptor, &number) ||
            drmdrv_card_connect(descriptor, number) != AETHER_OK)
            return;
    }
    (void)drmdrv_card_dup(descriptor, copy);
}

bool __aether_card_map(int descriptor, uint64_t offset, size_t size,
                       void **window, int *error) {
    int status = drmdrv_card_map(descriptor, offset, size, window);
    if (status == AETHER_NOT_FOUND)
        return false;
    /* A card asked for a window it did not make: the mapping is a buffer's and
       the address it is at is the buffer's own, so there is nothing here that
       could be honoured. */
    *error = status == AETHER_OK ? 0 : card_errno(status);
    return true;
}

bool __aether_card_mapped(uintptr_t address, size_t size) {
    return drmdrv_card_mapped(address, size);
}
