#include "command.h"

int command(int argc, const char *const *argv) {
    if (argc < 2)
        return error("usage: umount DIRECTORY...", AETHER_INVALID);
    int status = root();
    if (status)
        return error("fs/root", status);
    int result = 0;
    for (int i = 1; i < argc; ++i) {
        char *path = absolute(argv[i]);
        status = path ? tree_unmount(&tree, path) : AETHER_NO_MEMORY;
        ufree(path);
        if (status)
            result = error(argv[i], status);
    }
    return result;
}
