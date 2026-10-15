/* `quotactl`, refused, with its header installed.

   The call asks a filesystem for the disk-quota record of a user or a group,
   or sets one: a soft limit, a hard limit, a grace period and how much is in
   use. There is nothing of that kind here. `AETHER_POSIX_MOUNT` is the four
   operations a mount needs and carries no notion of a per-user allowance, so
   the server has no operation to reach for and `ENOSYS` is the answer -- the
   same answer `sys/quota.h`'s call gets on a filesystem with no quota.

   The header follows from the rule `personality.c` and `mount-api.c` are
   written under: it declares something a program may name, and a declaration
   with nothing behind it is worse than none. systemd is what wanted it --
   `src/shared/quota-util.c` includes the header outright, and its
   `quotactl_devnum`/`quotactl_path` wrappers are what the rest of systemd
   asks through. */

#include <errno.h>
#include <sys/quota.h>

int __quotactl(int cmd, const char *special, int id, __caddr_t addr) {
    (void)cmd;
    (void)special;
    (void)id;
    (void)addr;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__quotactl) weak_alias(__quotactl, quotactl);
