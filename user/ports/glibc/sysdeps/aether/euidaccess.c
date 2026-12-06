#include <fcntl.h>
#include <unistd.h>

int __euidaccess(const char *file, int mode) {
    return __faccessat(AT_FDCWD, file, mode, AT_EACCESS);
}
weak_alias(__euidaccess, euidaccess) weak_alias(__euidaccess, eaccess)
