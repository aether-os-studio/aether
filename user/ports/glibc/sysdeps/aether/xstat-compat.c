/* The pre-2.33 `stat` wrappers, as compatibility symbols only: binaries built
   against an older glibc (NVIDIA's EGL and GL among them) still import them. */

#include <errno.h>
#include <fcntl.h>
#include <shlib-compat.h>
#include <stddef.h>
#include <sys/stat.h>

#if SHLIB_COMPAT(libc, GLIBC_2_0, GLIBC_2_33)

/* `struct stat` is the kernel's here, so the old version numbers (Linux's
   `_STAT_VER_KERNEL` 0 and `_STAT_VER_LINUX` 1) all mean the same layout. */
static int version_known(int vers) {
    if (vers == 0 || vers == 1)
        return 1;
    __set_errno(EINVAL);
    return 0;
}

int attribute_compat_text_section __aether_xstat_compat(int vers,
                                                        const char *file,
                                                        struct stat64 *buf) {
    return version_known(vers) ? __fstatat64(AT_FDCWD, file, buf, 0) : -1;
}

int attribute_compat_text_section __aether_lxstat_compat(int vers,
                                                         const char *file,
                                                         struct stat64 *buf) {
    return version_known(vers)
               ? __fstatat64(AT_FDCWD, file, buf, AT_SYMLINK_NOFOLLOW)
               : -1;
}

int attribute_compat_text_section __aether_fxstat_compat(int vers, int fd,
                                                         struct stat64 *buf) {
    return version_known(vers) ? __fstat64(fd, buf) : -1;
}

int attribute_compat_text_section __aether_fxstatat_compat(int vers, int fd,
                                                           const char *file,
                                                           struct stat64 *buf,
                                                           int flag) {
    return version_known(vers) ? __fstatat64(fd, file, buf, flag) : -1;
}

/* `_MKNOD_VER` was 0 on every 64-bit Linux ABI. */
int attribute_compat_text_section __aether_xmknodat_compat(int vers, int fd,
                                                           const char *path,
                                                           mode_t mode,
                                                           dev_t *dev) {
    if (vers != 0 || dev == NULL) {
        __set_errno(EINVAL);
        return -1;
    }
    return __mknodat(fd, path, mode, *dev);
}

int attribute_compat_text_section __aether_xmknod_compat(int vers,
                                                         const char *path,
                                                         mode_t mode,
                                                         dev_t *dev) {
    return __aether_xmknodat_compat(vers, AT_FDCWD, path, mode, dev);
}

compat_symbol(libc, __aether_xstat_compat, __xstat, GLIBC_2_0);
compat_symbol(libc, __aether_lxstat_compat, __lxstat, GLIBC_2_0);
compat_symbol(libc, __aether_fxstat_compat, __fxstat, GLIBC_2_0);
compat_symbol(libc, __aether_xmknod_compat, __xmknod, GLIBC_2_0);

/* The same functions under their 64-bit names: the layouts are identical. */
strong_alias(__aether_xstat_compat, __aether_xstat64_compat);
strong_alias(__aether_lxstat_compat, __aether_lxstat64_compat);
strong_alias(__aether_fxstat_compat, __aether_fxstat64_compat);
compat_symbol(libc, __aether_xstat64_compat, __xstat64, GLIBC_2_2);
compat_symbol(libc, __aether_lxstat64_compat, __lxstat64, GLIBC_2_2);
compat_symbol(libc, __aether_fxstat64_compat, __fxstat64, GLIBC_2_2);

strong_alias(__aether_fxstatat_compat, __aether_fxstatat64_compat);
compat_symbol(libc, __aether_fxstatat_compat, __fxstatat, GLIBC_2_4);
compat_symbol(libc, __aether_fxstatat64_compat, __fxstatat64, GLIBC_2_4);
compat_symbol(libc, __aether_xmknodat_compat, __xmknodat, GLIBC_2_4);

#endif
