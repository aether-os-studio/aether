#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    struct statx sx;
    struct stat ordinary;
    const int modes[] = {AT_STATX_SYNC_AS_STAT, AT_STATX_DONT_SYNC,
                         AT_STATX_FORCE_SYNC};
    for (size_t index = 0; index < sizeof(modes) / sizeof(modes[0]); ++index) {
        if (statx(AT_FDCWD, "/proc", AT_NO_AUTOMOUNT | modes[index],
                  STATX_BASIC_STATS | STATX_MNT_ID, &sx) != 0 ||
            (sx.stx_mask & STATX_MNT_ID) == 0 ||
            (sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) == 0 ||
            (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) == 0 ||
            stat("/proc", &ordinary) != 0 || sx.stx_mnt_id != ordinary.st_dev ||
            sx.stx_ino != ordinary.st_ino)
            return 90;
    }
    if (statx(AT_FDCWD, "/proc/self", AT_STATX_DONT_SYNC, STATX_BASIC_STATS,
              &sx) != 0 ||
        (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0)
        return 90;
    int descriptor = open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0)
        return 90;
    int result = statx(descriptor, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC,
                       STATX_BASIC_STATS | STATX_MNT_ID, &sx);
    if (close(descriptor) != 0 || result != 0 ||
        (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) == 0)
        return 90;
    errno = 0;
    if (statx(AT_FDCWD, "/proc", AT_STATX_SYNC_TYPE, STATX_BASIC_STATS, &sx) !=
            -1 ||
        errno != EINVAL)
        return 90;
    int source = memfd_create("clone-source", MFD_CLOEXEC);
    int target = memfd_create("clone-target", MFD_CLOEXEC);
    if (source < 0 || target < 0)
        return 91;
    errno = 0;
    if (ioctl(target, _IOW(0x94, 9, int), source) != -1 ||
        errno != EOPNOTSUPP || close(source) != 0 || close(target) != 0)
        return 91;
    puts("libc: statx mount metadata passed");
    return 0;
}
