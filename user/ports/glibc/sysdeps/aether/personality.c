#include <errno.h>
#include <limits.h>
#include <sys/personality.h>

int __personality(unsigned long int persona) {
    const unsigned long int supported = PER_MASK | ADDR_NO_RANDOMIZE;
    if (persona == ULONG_MAX || persona == UINT_MAX)
        return PER_LINUX;
    if ((persona & PER_MASK) != PER_LINUX || (persona & ~supported) != 0) {
        __set_errno(ENOSYS);
        return -1;
    }
    return PER_LINUX;
}
libc_hidden_def(__personality) weak_alias(__personality, personality);
