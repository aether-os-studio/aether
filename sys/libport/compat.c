#include "port.h"
#include <grp.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long _Unwind_Word;
typedef int _Unwind_Reason_Code;

_Unwind_Reason_Code _Unwind_RaiseException(void *exception) {
    (void)exception;
    return 9;
}

void _Unwind_Resume(void *exception) {
    (void)exception;
    abort();
}

void _Unwind_DeleteException(void *exception) { (void)exception; }
void _Unwind_SetGR(void *context, int register_number, _Unwind_Word value) {
    (void)context;
    (void)register_number;
    (void)value;
}
void _Unwind_SetIP(void *context, _Unwind_Word value) {
    (void)context;
    (void)value;
}
_Unwind_Word _Unwind_GetLanguageSpecificData(void *context) {
    (void)context;
    return 0;
}
_Unwind_Word _Unwind_GetIP(void *context) {
    (void)context;
    return 0;
}
_Unwind_Word _Unwind_GetRegionStart(void *context) {
    (void)context;
    return 0;
}

char *__cxa_demangle(const char *name, char *buffer, size_t *length,
                     int *status) {
    (void)name;
    (void)buffer;
    (void)length;
    if (status)
        *status = -2;
    return NULL;
}

static struct group default_group = {
    .gr_name = (char *)"users",
    .gr_passwd = (char *)"x",
    .gr_gid = 0,
    .gr_mem = NULL,
};

struct group *getgrgid(gid_t id) {
    default_group.gr_gid = id;
    return &default_group;
}

struct group *getgrnam(const char *name) {
    (void)name;
    return &default_group;
}

int getgrgid_r(gid_t id, struct group *result, char *buffer, size_t size,
               struct group **out) {
    (void)buffer;
    if (!result || !out || size < 1)
        return ERANGE;
    *result = *getgrgid(id);
    *out = result;
    return 0;
}

int getgrnam_r(const char *name, struct group *result, char *buffer,
               size_t size, struct group **out) {
    (void)name;
    return getgrgid_r(0, result, buffer, size, out);
}

void tzset(void) {}

int _get_timezone(long *offset) {
    if (!offset)
        return EINVAL;
    *offset = 0;
    return 0;
}

long long _ftelli64(FILE *stream) { return (long long)ftello(stream); }

int _fseeki64(FILE *stream, long long offset, int whence) {
    return fseeko(stream, (off_t)offset, whence);
}

int lchmod(const char *path, mode_t mode) {
    (void)path;
    (void)mode;
    return port_error(ENOTSUP);
}

int utimes(const char *path, const struct timeval times[2]) {
    (void)path;
    (void)times;
    return port_error(ENOTSUP);
}

int utimensat(int directory, const char *path, const struct timespec times[2],
              int flags) {
    (void)directory;
    (void)path;
    (void)times;
    (void)flags;
    return port_error(ENOTSUP);
}

int mknod(const char *path, mode_t mode, dev_t device) {
    (void)path;
    (void)mode;
    (void)device;
    return port_error(ENOTSUP);
}

int mkfifo(const char *path, mode_t mode) {
    (void)path;
    (void)mode;
    return port_error(ENOTSUP);
}

pid_t vfork(void) { return fork(); }
