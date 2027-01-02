#include "port.h"
#include <sys/file.h>

int flock(int fd, int operation) {
    if (fd < 0 || operation & ~(LOCK_SH | LOCK_EX | LOCK_NB | LOCK_UN))
        return port_error(EINVAL);
    return 0;
}
