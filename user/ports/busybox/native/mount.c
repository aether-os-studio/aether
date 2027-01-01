#include "command.h"

int command(int argc, const char *const *argv) {
    if (argc != 1 && argc != 3)
        return error("usage: mount [FS_SERVICE DIRECTORY]", AETHER_INVALID);
    int status = root();
    if (status)
        return error("fs/root", status);
    if (argc == 3) {
        char *path = absolute(argv[2]);
        status = path ? tree_mount(&tree, path, argv[1]) : AETHER_NO_MEMORY;
        ufree(path);
        return status ? error(argv[2], status) : 0;
    }
    uint64_t cursor = 0;
    char *path, *source;
    while (!(status = tree_mount_next(&tree, &cursor, &path, &source))) {
        status = print("%s on %s\n", source, path);
        ufree(path);
        if (status)
            return status;
    }
    return status == AETHER_NOT_FOUND ? 0 : error("mount list", status);
}
