#include "os-compatibility.h"
#include <port-ipc.h>
#include <unistd.h>

int os_create_anonymous_file(off_t size) {
    return size > 0 && (uint64_t)size <= SIZE_MAX
               ? port_memory_create((size_t)size)
               : -1;
}

int os_resize_anonymous_file(int fd, off_t size) { return ftruncate(fd, size); }
