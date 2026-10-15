/* `ptsname` and `__ptsname_internal`: the slave that goes with a master.

   Linux asks the master for its pair's number with the `TIOCGPTN` ioctl and
   builds the path from it. This is the same question in the same shape -- the
   request word of `AETHER_POSIX_FD_IOCTL` carries the pty's own request
   numbers, and the answer is the number the server gave the pair -- so there
   is one implementation for both systems and it is written here because the
   rest of the call is a name: `/dev/pts/` and the number in decimal.

   Three answers are worth naming. A descriptor that is not the master of a
   pair is refused by the server with ENOTTY, which is what `grantpt` looks for
   to tell a caller it was given the wrong descriptor. A buffer that cannot
   hold the whole path and its null is ERANGE, and it is the *whole* path that
   has to fit: `grantpt` calls this in a loop that doubles the buffer until the
   name is in it, and it decides by looking for the null. And `stp`, when it is
   not null, is asked for the slave's own status -- which is why the path is
   built before the stat and not after the caller has been handed it. */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

#define DEVPTS "/dev/pts/"
#define DEVPTS_LENGTH (sizeof(DEVPTS) - 1)
/* A number that is unsigned 32-bit cannot need more than ten digits, and the
   path is the prefix, those digits and a null. */
#define MASTER_NAME_MAX (DEVPTS_LENGTH + 11)

int __ptsname_internal(int fd, char *buf, size_t buflen, struct stat64 *stp) {
    if (buf == NULL)
        return EINVAL;
    if (fd < 0)
        return EBADF;

    int error = __aether_connect();
    if (error != 0)
        return error;
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)fd, &snapshot);
    if (error != 0 || snapshot.object == 0)
        return error != 0 ? error : EBADF;

    uint32_t number = 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_IOCTL,
        .arguments = {(uint64_t)(uint32_t)fd, snapshot.object, sizeof(number),
                      AETHER_POSIX_PTY_NUMBER}};
    size_t used = 0;
    error = __aether_room_request(&control, &number, sizeof(number), &used);
    if (error != 0) {
        __set_errno(error);
        return error;
    }
    /* A pair was found, so the answer is its number and nothing else; any
       other length is a server this does not know how to read. */
    if (used != sizeof(number)) {
        __set_errno(EIO);
        return EIO;
    }

    char name[MASTER_NAME_MAX];
    memcpy(name, DEVPTS, DEVPTS_LENGTH);
    size_t length = DEVPTS_LENGTH;
    char digits[10];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + number % 10U);
        number /= 10U;
    } while (number != 0);
    while (count != 0)
        name[length++] = digits[--count];
    name[length] = '\0';

    if (length + 1 > buflen) {
        __set_errno(ERANGE);
        return ERANGE;
    }
    memcpy(buf, name, length + 1);

    if (stp != NULL && __stat64(buf, stp) < 0)
        return errno;
    return 0;
}

int __ptsname_r(int fd, char *buf, size_t buflen) {
    return __ptsname_internal(fd, buf, buflen, NULL);
}
libc_hidden_def(__ptsname_r) weak_alias(__ptsname_r, ptsname_r);

/* The same answer into a buffer of the library's own, which the next call
   overwrites -- the interface gives it nowhere else to put it. */
char *ptsname(int fd) {
    static char buffer[MASTER_NAME_MAX];
    return __ptsname_r(fd, buffer, sizeof(buffer)) != 0 ? NULL : buffer;
}
