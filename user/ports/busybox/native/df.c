#include "command.h"

static int report(const char *source, const char *path, uint64_t inode) {
    struct aether_fs_space space;
    int status = tree_query_space(&tree, inode, &space);
    if (status)
        return error(path, status);
    if (space.free_blocks > space.blocks)
        return error(path, AETHER_INVALID);
    uint64_t used = space.blocks - space.free_blocks;
    uint64_t available = space.free_blocks > space.reserved_blocks
                             ? space.free_blocks - space.reserved_blocks
                             : 0;
    return print("%s\t%llu\t%llu\t%llu\t%llu\t%s\n", source,
                 (unsigned long long)space.block_size,
                 (unsigned long long)space.blocks, (unsigned long long)used,
                 (unsigned long long)available, path);
}

int command(int argc, const char *const *argv) {
    int status = root();
    if (status)
        return error("fs/root", status);
    status = print("Filesystem\tBlock-size\tBlocks\tUsed\tAvailable\tPath\n");
    if (status)
        return status;
    int result = 0;
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) {
            char *path = absolute(argv[i]);
            struct tree_info info;
            status =
                path ? tree_lookup(&tree, path, true, &info) : AETHER_NO_MEMORY;
            ufree(path);
            status =
                status ? error(argv[i], status) : report("-", argv[i], info.id);
            if (status)
                result = status;
        }
        return result;
    }
    uint64_t cursor = 0;
    char *path, *source;
    while (!(status = tree_mount_next(&tree, &cursor, &path, &source))) {
        int row = report(source, path, cursor);
        ufree(path);
        if (row)
            result = row;
    }
    return status == AETHER_NOT_FOUND ? result : error("mount list", status);
}
