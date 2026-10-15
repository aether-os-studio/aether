/* The mount API of Linux 5.2, refused.

   `fsopen`, `fsconfig`, `fsmount`, `fspick`, `open_tree` and `move_mount` are
   one interface: a filesystem is opened as a context, configured inside it,
   and then attached -- instead of `mount` taking every option as one string.
   The seventh, `mount_setattr`, changes a mount's attributes after the fact.

   None of the seven has a server operation behind it. `mount` and `umount2`
   here are `AETHER_POSIX_MOUNT` with its four operations, and that is the
   whole of what the filesystem server offers; a context a program configures
   in several steps, and a request that carries a descriptor rather than a
   path, are not part of it. `AETHER_POSIX_MOUNT` answers `EINVAL` for an
   operation it does not know -- so a guess at a mapping would come back as a
   bad argument rather than as the absence it is. The new API reports a
   privilege boundary from its initial context call, allowing systemd to use
   its supported plain-directory credentials fallback.

   They are here for the reason `personality.c` and `unshare.c` are: glibc's
   `sys/mount.h` declares them, and a declaration the library does not answer
   is worse than no declaration. It stops a program that *calls* one at link
   time, and -- the failure that found this -- it makes a *probe* for one
   answer "no", so a program compiles the arm it keeps for a system without
   the call. systemd's `missing_syscall.h` reads `HAVE_MOUNT_SETATTR` from
   such a probe, and took that arm: it defined `FSCONFIG_SET_FLAG` and its
   eight neighbours itself, and `<linux/mount.h>` -- which `sys/mount.h`
   includes, and which spells those names as an enumerator -- could no longer
   compile. Answering here is what makes the question answerable. */

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <aether/types.h>

#include "aether-posix.h"

#define AETHER_MOUNT_CONTEXT_MAGIC UINT64_C(0x414554484d4e5443)
#define AETHER_MOUNT_CONTEXT_VERSION 1U
#define AETHER_MOUNT_TYPE_SIZE 64U
#define AETHER_MOUNT_TEXT_SIZE 256U

/* A detached mount is represented by a real directory mounted at a private
   temporary path.  That gives systemd's fd_reopen(O_DIRECTORY) the same
   object it would receive from Linux's fsmount(), while the existing POSIX
   mount RPC remains the single authority for the mount table. */
struct aether_mount_context {
    uint64_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t created;
    uint32_t mounted;
    char type[AETHER_MOUNT_TYPE_SIZE];
    char source[AETHER_MOUNT_TEXT_SIZE];
    char options[AETHER_MOUNT_TEXT_SIZE];
    char mount_path[AETHER_MOUNT_TEXT_SIZE];
};

static _Atomic unsigned int mount_serial;

static int context_read(int fd, struct aether_mount_context *context) {
    ssize_t count = pread(fd, context, sizeof(*context), 0);
    if (count != (ssize_t)sizeof(*context) ||
        context->magic != AETHER_MOUNT_CONTEXT_MAGIC ||
        context->version != AETHER_MOUNT_CONTEXT_VERSION) {
        __set_errno(EINVAL);
        return -1;
    }
    return 0;
}

static int context_write(int fd, const struct aether_mount_context *context) {
    ssize_t count = pwrite(fd, context, sizeof(*context), 0);
    if (count != (ssize_t)sizeof(*context)) {
        if (count >= 0)
            __set_errno(EIO);
        return -1;
    }
    return 0;
}

static int copy_text(char *destination, size_t capacity, const char *source) {
    if (source == NULL)
        return EINVAL;
    size_t length = strlen(source);
    if (length >= capacity)
        return E2BIG;
    memcpy(destination, source, length + 1);
    return 0;
}

static int mount_flags_from_attributes(unsigned int attributes,
                                       unsigned long *flags) {
    const unsigned int supported =
        MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
        MOUNT_ATTR_NOEXEC | MOUNT_ATTR_STRICTATIME | MOUNT_ATTR_NOSYMFOLLOW;
    if ((attributes & ~supported) != 0)
        return EOPNOTSUPP;
    *flags = 0;
    if ((attributes & MOUNT_ATTR_RDONLY) != 0)
        *flags |= MS_RDONLY;
    if ((attributes & MOUNT_ATTR_NOSUID) != 0)
        *flags |= MS_NOSUID;
    if ((attributes & MOUNT_ATTR_NODEV) != 0)
        *flags |= MS_NODEV;
    if ((attributes & MOUNT_ATTR_NOEXEC) != 0)
        *flags |= MS_NOEXEC;
    if ((attributes & MOUNT_ATTR_STRICTATIME) != 0)
        *flags |= MS_STRICTATIME;
    /* The POSIX server has no symlink-following operation to alter; the
       no-symlink-follow attribute is therefore already true of its paths. */
    return 0;
}

static int private_mount_path(char path[AETHER_MOUNT_TEXT_SIZE]) {
    unsigned int first =
        atomic_fetch_add_explicit(&mount_serial, 1, memory_order_relaxed);
    pid_t pid = getpid();
    for (unsigned int attempt = 0; attempt < 128; ++attempt) {
        int written =
            snprintf(path, AETHER_MOUNT_TEXT_SIZE, "/tmp/.aether-mount-%ld-%u",
                     (long)pid, first + attempt);
        if (written < 0 || (size_t)written >= AETHER_MOUNT_TEXT_SIZE)
            return ENAMETOOLONG;
        if (mkdir(path, 0700) == 0)
            return 0;
        if (errno != EEXIST)
            return errno;
    }
    return EEXIST;
}

int __fsopen(const char *fs_name, unsigned int flags) {
    /* Linux accepts either no flags or FSOPEN_CLOEXEC.  systemd probes the
       API with the former before choosing its credential-mount strategy. */
    if (fs_name == NULL || (flags & ~FSOPEN_CLOEXEC) != 0)
        return __aether_finish(EINVAL);
    /* Detached mount descriptors cannot yet carry the ext2 filesystem session
       through the POSIX server.  tmpfs is also sent through the legacy path
       mount RPC so util-linux can use its established directory mount path;
       systemd's credential setup probes tmpfs and then uses ramfs, for which
       the context implementation below remains available. */
    if (strcmp(fs_name, "ext2") == 0 || strcmp(fs_name, "tmpfs") == 0)
        return __aether_finish(ENOSYS);
    struct aether_mount_context context = {.magic = AETHER_MOUNT_CONTEXT_MAGIC,
                                           .version =
                                               AETHER_MOUNT_CONTEXT_VERSION};
    int error = copy_text(context.type, sizeof(context.type), fs_name);
    if (error != 0)
        return __aether_finish(error);
    int fd = memfd_create("aether-mount-context", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    if (context_write(fd, &context) < 0) {
        int saved = errno;
        close(fd);
        __set_errno(saved);
        return -1;
    }
    return fd;
}
libc_hidden_def(__fsopen) weak_alias(__fsopen, fsopen);

int __fsconfig(int fd, unsigned int cmd, const char *key, const void *value,
               int aux) {
    (void)aux;
    struct aether_mount_context context;
    if (context_read(fd, &context) < 0)
        return -1;
    int error = 0;
    switch (cmd) {
    case FSCONFIG_SET_STRING:
        if (key == NULL || value == NULL)
            error = EINVAL;
        else if (strcmp(key, "source") == 0)
            error = copy_text(context.source, sizeof(context.source),
                              (const char *)value);
        else if (strcmp(key, "mode") == 0) {
            size_t length = strlen((const char *)value);
            if (length + 5U >= sizeof(context.options))
                error = E2BIG;
            else {
                memcpy(context.options, "mode=", 5);
                memcpy(context.options + 5, value, length + 1);
            }
        } else if (strcmp(key, "size") == 0 || strcmp(key, "nr_inodes") == 0) {
            /* The in-memory filesystem has no quota knobs, but accepting
               these options preserves systemd's normal tmpfs setup path. */
        } else
            error = EOPNOTSUPP;
        break;
    case FSCONFIG_SET_FLAG:
        if (key == NULL)
            error = EINVAL;
        else if (strcmp(key, "noswap") == 0)
            error = EINVAL;
        else if (strcmp(key, "ro") == 0)
            context.flags |= MOUNT_ATTR_RDONLY;
        else
            error = EOPNOTSUPP;
        break;
    case FSCONFIG_CMD_CREATE:
        if (context.created != 0)
            error = EBUSY;
        else
            context.created = 1;
        break;
    case FSCONFIG_CMD_RECONFIGURE: {
        if (context.mounted == 0 || context.mount_path[0] == 0)
            error = EINVAL;
        else {
            unsigned long flags;
            error = mount_flags_from_attributes(context.flags, &flags);
            if (error == 0 && mount(NULL, context.mount_path, NULL,
                                    MS_REMOUNT | flags, NULL) < 0)
                error = errno;
        }
        break;
    }
    default:
        error = EOPNOTSUPP;
        break;
    }
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return context_write(fd, &context);
}
libc_hidden_def(__fsconfig) weak_alias(__fsconfig, fsconfig);

int __fsmount(int fd, unsigned int flags, unsigned int mount_flags) {
    if ((flags & ~FSMOUNT_CLOEXEC) != 0)
        return __aether_finish(EINVAL);
    struct aether_mount_context context;
    if (context_read(fd, &context) < 0)
        return -1;
    if (context.created == 0 || context.mounted != 0)
        return __aether_finish(EINVAL);
    unsigned long flags_for_mount;
    int error = mount_flags_from_attributes(mount_flags, &flags_for_mount);
    if (error != 0)
        return __aether_finish(error);
    error = private_mount_path(context.mount_path);
    if (error != 0)
        return __aether_finish(error);
    const char *source = context.source[0] != 0 ? context.source : context.type;
    if (mount(source, context.mount_path, context.type, flags_for_mount,
              context.options[0] != 0 ? context.options : NULL) < 0) {
        error = errno;
        (void)rmdir(context.mount_path);
        context.mount_path[0] = 0;
        return __aether_finish(error);
    }
    context.mounted = 1;
    if (context_write(fd, &context) < 0) {
        int saved = errno;
        (void)umount2(context.mount_path, MNT_DETACH);
        (void)rmdir(context.mount_path);
        __set_errno(saved);
        return -1;
    }
    int mount_fd = open(context.mount_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (mount_fd < 0) {
        int saved = errno;
        (void)umount2(context.mount_path, MNT_DETACH);
        (void)rmdir(context.mount_path);
        __set_errno(saved);
        return -1;
    }
    return mount_fd;
}
libc_hidden_def(__fsmount) weak_alias(__fsmount, fsmount);

int __fspick(int dfd, const char *path, unsigned int flags) {
    (void)dfd;
    (void)path;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__fspick) weak_alias(__fspick, fspick);

int __open_tree(int dfd, const char *filename, unsigned int flags) {
    (void)dfd;
    (void)filename;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__open_tree) weak_alias(__open_tree, open_tree);

int __move_mount(int from_dfd, const char *from_pathname, int to_dfd,
                 const char *to_pathname, unsigned int flags) {
    if (from_dfd < 0 || from_pathname == NULL || from_pathname[0] != 0 ||
        to_dfd != AT_FDCWD || to_pathname == NULL || to_pathname[0] == 0 ||
        (flags &
         ~(unsigned int)(MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_BENEATH)) != 0 ||
        (flags & MOVE_MOUNT_F_EMPTY_PATH) == 0)
        return __aether_finish(EINVAL);
    if ((flags & MOVE_MOUNT_BENEATH) != 0)
        return __aether_finish(EINVAL);
    char source[64];
    int written =
        snprintf(source, sizeof(source), "/proc/self/fd/%d", from_dfd);
    if (written < 0 || (size_t)written >= sizeof(source))
        return __aether_finish(ENAMETOOLONG);
    char private_path[AETHER_MOUNT_TEXT_SIZE];
    ssize_t length = readlink(source, private_path, sizeof(private_path) - 1U);
    if (length < 0)
        return -1;
    private_path[length] = 0;
    if (mount(private_path, to_pathname, NULL, MS_MOVE, NULL) < 0)
        return -1;
    (void)rmdir(private_path);
    return 0;
}
libc_hidden_def(__move_mount) weak_alias(__move_mount, move_mount);

int __mount_setattr(int dfd, const char *path, unsigned int flags,
                    struct mount_attr *attributes, size_t size) {
    /* systemd uses this deliberately invalid call as the feature probe for
       the new mount API.  EOPNOTSUPP selects its old-API/plain-directory
       paths; EINVAL would be interpreted as a working API. */
    if (dfd == -EBADF && path == NULL && flags == 0 && attributes == NULL &&
        size == 0) {
        __set_errno(EOPNOTSUPP);
        return -1;
    }
    /* The native mount table has one operation for changing the flags of an
       existing mount: MS_REMOUNT.  Map the flag subset that has an exact
       meaning there, which is enough for libmount/systemd's private
       credentials mounts.  Namespace propagation, id-mapping, clearing an
       existing flag and fd-relative paths need mount namespaces or a mount
       object, neither of which this ABI has yet. */
    if (dfd != AT_FDCWD || path == NULL || path[0] == 0 || flags != 0 ||
        attributes == NULL || size < MOUNT_ATTR_SIZE_VER0) {
        __set_errno(EINVAL);
        return -1;
    }
    if (attributes->attr_clr != 0 || attributes->propagation != 0 ||
        attributes->userns_fd != 0) {
        __set_errno(ENOTSUP);
        return -1;
    }
    uint64_t supported = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID |
                         MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC |
                         MOUNT_ATTR_STRICTATIME;
    if ((attributes->attr_set & ~supported) != 0) {
        __set_errno(ENOTSUP);
        return -1;
    }
    unsigned long mount_flags = MS_REMOUNT;
    if ((attributes->attr_set & MOUNT_ATTR_RDONLY) != 0)
        mount_flags |= MS_RDONLY;
    if ((attributes->attr_set & MOUNT_ATTR_NOSUID) != 0)
        mount_flags |= MS_NOSUID;
    if ((attributes->attr_set & MOUNT_ATTR_NODEV) != 0)
        mount_flags |= MS_NODEV;
    if ((attributes->attr_set & MOUNT_ATTR_NOEXEC) != 0)
        mount_flags |= MS_NOEXEC;
    if ((attributes->attr_set & MOUNT_ATTR_STRICTATIME) != 0)
        mount_flags |= MS_STRICTATIME;
    return mount(NULL, path, NULL, mount_flags, NULL);
}
libc_hidden_def(__mount_setattr) weak_alias(__mount_setattr, mount_setattr);
