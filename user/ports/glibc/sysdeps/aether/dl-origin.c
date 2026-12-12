/* Resolve the main executable's $ORIGIN through the POSIX server. */
#include <fcntl.h>
#include <ldsodefs.h>
#include <scratch_buffer.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *_dl_get_origin(void) {
    struct scratch_buffer buffer;
    scratch_buffer_init(&buffer);
    char *result = (char *)-1;
    const char *path = GLRO(dl_origin_path);
    size_t length = path != NULL ? strlen(path) : 0;
    while (true) {
        ssize_t used =
            readlinkat(AT_FDCWD, "/proc/self/exe", buffer.data, buffer.length);
        if (used <= 0)
            break;
        if ((size_t)used < buffer.length) {
            const char *name = buffer.data;
            if (name[0] == '/') {
                path = name;
                length = (size_t)used;
                while (length > 1 && path[length - 1] != '/')
                    --length;
            }
            break;
        }
        if (!scratch_buffer_grow(&buffer))
            break;
    }
    if (path != NULL) {
        while (length > 1 && path[length - 1] == '/')
            --length;
        char *origin = malloc(length + 1);
        if (origin != NULL) {
            memcpy(origin, path, length);
            origin[length] = '\0';
            result = origin;
        }
    }
    scratch_buffer_free(&buffer);
    return result;
}

char *_dl_canonicalize(int fd) {
    (void)fd;
    return NULL;
}
