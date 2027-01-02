#include "port.h"
#include <sys/xattr.h>

ssize_t getxattr(const char *path, const char *name, void *value, size_t size) {
    (void)path;
    (void)name;
    (void)value;
    (void)size;
    return port_error(ENOTSUP);
}

ssize_t lgetxattr(const char *path, const char *name, void *value,
                  size_t size) {
    return getxattr(path, name, value, size);
}

ssize_t fgetxattr(int fd, const char *name, void *value, size_t size) {
    (void)fd;
    return getxattr(NULL, name, value, size);
}

int setxattr(const char *path, const char *name, const void *value, size_t size,
             int flags) {
    (void)path;
    (void)name;
    (void)value;
    (void)size;
    (void)flags;
    return port_error(ENOTSUP);
}

int lsetxattr(const char *path, const char *name, const void *value,
              size_t size, int flags) {
    return setxattr(path, name, value, size, flags);
}

int fsetxattr(int fd, const char *name, const void *value, size_t size,
              int flags) {
    (void)fd;
    return setxattr(NULL, name, value, size, flags);
}

int removexattr(const char *path, const char *name) {
    (void)path;
    (void)name;
    return port_error(ENOTSUP);
}

int lremovexattr(const char *path, const char *name) {
    return removexattr(path, name);
}

int fremovexattr(int fd, const char *name) {
    (void)fd;
    return removexattr(NULL, name);
}

ssize_t listxattr(const char *path, char *list, size_t size) {
    (void)path;
    (void)list;
    (void)size;
    return port_error(ENOTSUP);
}

ssize_t llistxattr(const char *path, char *list, size_t size) {
    return listxattr(path, list, size);
}

ssize_t flistxattr(int fd, char *list, size_t size) {
    (void)fd;
    return listxattr(NULL, list, size);
}
