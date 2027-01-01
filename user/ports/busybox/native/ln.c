#include "command.h"

int command(int argc, const char *const *argv) {
    if (argc != 4 || !uequal(argv[1], "-s"))
        return error("usage: ln -s TARGET LINK", AETHER_INVALID);
    char *path = absolute(argv[3]);
    if (!path)
        return error(argv[3], AETHER_NO_MEMORY);
    int status = root();
    struct tree_info info;
    struct bytes combined = {0};
    if (!status && !tree_lookup(&tree, path, true, &info) &&
        (info.mode & TREE_KIND) == TREE_DIRECTORY) {
        const char *base = argv[2];
        for (const char *p = base; *p; ++p)
            if (*p == '/' && p[1])
                base = p + 1;
        status = append(&combined, path, strlen(path));
        if (!status)
            status = append(&combined, "/", 1);
        if (!status)
            status = append(&combined, base, strlen(base));
    }
    if (!status)
        status =
            tree_symlink(&tree, argv[2], combined.data ? combined.data : path);
    ufree(combined.data);
    ufree(path);
    return status ? error(argv[3], status) : 0;
}
