/* `statx`, which is `stat` with the fields a caller names.

   What glibc gives an architecture without the system call is an emulation
   over `fstatat64`, and it fills everything a `struct stat` holds -- which is
   not everything `statx` is asked for. The field it cannot answer is
   `stx_mnt_id`, the mount the file is in, and that field is the reason this
   file exists: systemd's `chase` asks for it, and a `statx` that comes back
   without it is answered with `EUNATCH` -- "protocol driver not attached" --
   for every path it is handed. Nothing that reads a path works after that:
   every config file, every device, every socket under a directory.

   The mount is known here. `struct stat` carries it as `st_dev`, which this
   port sets to the number `/proc` names a mount by -- the first field of
   `mountinfo`, the `mnt_id` line of `fdinfo` (see `__aether_stat_fill`), so a
   program that cross-checks the three is told one story. The emulation's other
   choices are kept as they were, because a caller may be comparing against
   them: the flags it accepts, the sync flags it clears before asking, and the
   `STATX_BASIC_STATS` mask.

   `stx_mask` says what is in the structure rather than what was asked for,
   which is what the emulation does and what a reader of it expects. */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "aether-posix.h"

static struct statx_timestamp statx_timestamp(struct timespec tv) {
    return (struct statx_timestamp){tv.tv_sec, tv.tv_nsec};
}

static void statx_fill(struct statx *buffer, const struct stat *status,
                       uint32_t flags) {
    *buffer = (struct statx){.stx_mask = STATX_BASIC_STATS | STATX_MNT_ID,
                             .stx_blksize = status->st_blksize,
                             .stx_nlink = status->st_nlink,
                             .stx_uid = status->st_uid,
                             .stx_gid = status->st_gid,
                             .stx_mode = status->st_mode,
                             .stx_ino = status->st_ino,
                             .stx_size = status->st_size,
                             .stx_blocks = status->st_blocks,
                             .stx_atime = statx_timestamp(status->st_atim),
                             .stx_ctime = statx_timestamp(status->st_ctim),
                             .stx_mtime = statx_timestamp(status->st_mtim),
                             .stx_rdev_major = major(status->st_rdev),
                             .stx_rdev_minor = minor(status->st_rdev),
                             .stx_dev_major = major(status->st_dev),
                             .stx_dev_minor = minor(status->st_dev),
                             .stx_mnt_id = (uint64_t)status->st_dev,
                             .stx_attributes_mask = STATX_ATTR_MOUNT_ROOT,
                             .stx_attributes =
                                 (flags & AETHER_POSIX_STAT_MOUNT_ROOT) != 0
                                     ? STATX_ATTR_MOUNT_ROOT
                                     : 0};
}

int statx(int directory, const char *path, int flags, unsigned int mask,
          struct statx *buffer) {
    /* Metadata comes directly from the filesystem server in all three modes. */
    const int supported = AT_EMPTY_PATH | AT_NO_AUTOMOUNT |
                          AT_SYMLINK_NOFOLLOW | AT_STATX_SYNC_TYPE;
    if ((flags & ~supported) != 0 ||
        (flags & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE)
        return __aether_finish(EINVAL);
    if (buffer == NULL)
        return __aether_finish(EFAULT);

    /* The declaration says the name is never zero, and the caller this exists
       for passes zero anyway: `AT_EMPTY_PATH` with no name is how a descriptor
       is asked about, and the kernel takes it. Reading the argument through a
       volatile place is what keeps that promise from being one the compiler
       may hold this function to -- a check an argument marked `__nonnull` is
       allowed to assume away is a check that is not there. */
    const char *name = *(const char *volatile *)&path;
    if (name == NULL) {
        if ((flags & AT_EMPTY_PATH) == 0)
            return __aether_finish(EFAULT);
        name = "";
    }

    struct stat status;
    uint32_t metadata = 0;
    int error;
    if (name[0] != 0)
        error = __aether_path_stat_metadata(directory, name,
                                            (flags & AT_SYMLINK_NOFOLLOW) != 0,
                                            &status, &metadata);
    else if ((flags & AT_EMPTY_PATH) == 0)
        /* An empty name is not a name, so the only way it can mean a file is
           if the caller said the descriptor is the file. */
        error = ENOENT;
    else if (directory == AT_FDCWD)
        error =
            __aether_path_stat_metadata(AT_FDCWD, ".", 0, &status, &metadata);
    else
        error = __aether_fd_stat_metadata(directory, &status, &metadata);
    if (error != 0)
        return __aether_finish(error);
    statx_fill(buffer, &status, metadata);
    return 0;
}
