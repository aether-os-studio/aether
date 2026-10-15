#include <errno.h>
#include <sys/reboot.h>

#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"

int reboot(int command) {
    switch ((unsigned int)command) {
    case RB_POWER_OFF:
    case RB_HALT_SYSTEM:
        return __aether_finish(__aether_errno(
            (int)aether_call6(AETHER_SYS_SYSTEM_SHUTDOWN, 0, 0, 0, 0, 0, 0)));
    case RB_ENABLE_CAD:
    case RB_DISABLE_CAD:
        return __aether_finish(EPERM);
    case RB_AUTOBOOT:
    case RB_SW_SUSPEND:
    case RB_KEXEC:
        return __aether_finish(ENOSYS);
    default:
        return __aether_finish(EINVAL);
    }
}
