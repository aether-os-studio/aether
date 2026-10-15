/* `setfsgid`, the group half of `setfsuid` beside this file: no second
   identity exists to be changed, so nothing is changed and the identity in
   force is what comes back. */

#include <sys/types.h>
#include <unistd.h>

int setfsgid(gid_t gid) {
    (void)gid;
    return (int)__getgid();
}
