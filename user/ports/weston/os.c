#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <port-ipc.h>
#include <stdlib.h>
#include <unistd.h>
#include "shared/os-compatibility.h"

struct ro_anonymous_file {
    int fd;
    size_t size;
};

int os_create_anonymous_file(off_t size) {
    if (size <= 0 || (uint64_t)size > SIZE_MAX) {
        errno = EINVAL;
        return -1;
    }
    return port_memory_create((size_t)size);
}

/* Keyboard maps are immutable once published. Clients receive only read and
 * map access, including clients that request a shared mapping. */
struct ro_anonymous_file *os_ro_anonymous_file_create(size_t size,
                                                      const char *data) {
    struct ro_anonymous_file *file = malloc(sizeof(*file));
    if (!file)
        return NULL;
    int64_t memory =
        aether_memory_create_shared(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        goto fail;
    int status = aether_memory_write((aether_handle_t)memory, 0, data, size);
    int64_t reader = status
                         ? status
                         : aether_duplicate_handle(
                               (aether_handle_t)memory, 0,
                               AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER |
                                   AETHER_RIGHT_MAP | AETHER_RIGHT_READ);
    (void)aether_destroy_handle((aether_handle_t)memory);
    if (reader < 0)
        goto fail;
    file->fd = port_memory_import((aether_handle_t)reader, size,
                                  PORT_MEMORY_READ_ONLY);
    if (file->fd < 0)
        goto fail;
    file->size = size;
    return file;
fail:
    free(file);
    return NULL;
}

void os_ro_anonymous_file_destroy(struct ro_anonymous_file *file) {
    if (file) {
        close(file->fd);
        free(file);
    }
}

size_t os_ro_anonymous_file_size(struct ro_anonymous_file *file) {
    return file->size;
}

int os_ro_anonymous_file_get_fd(struct ro_anonymous_file *file,
                                enum ro_anonymous_file_mapmode mode) {
    return fcntl(file->fd, F_DUPFD_CLOEXEC, 0);
}

int os_ro_anonymous_file_put_fd(int fd) { return close(fd); }
