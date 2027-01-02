#include "command.h"

int command(int argc, const char *const *argv) {
    if (argc < 3 || !*argv[1])
        return error("usage: chmod OCTAL_MODE FILE...", AETHER_INVALID);
    uint32_t mode = 0;
    for (const char *digit = argv[1]; *digit; ++digit) {
        if (*digit < '0' || *digit > '7' || mode > 0777U)
            return error(argv[1], AETHER_INVALID);
        mode = (mode << 3) | (uint32_t)(*digit - '0');
    }
    int status = root();
    if (status)
        return error("fs/root", status);
    int result = 0;
    for (int at = 2; at < argc; ++at) {
        char *path = absolute(argv[at]);
        struct tree_info info;
        status =
            path ? tree_lookup(&tree, path, true, &info) : AETHER_NO_MEMORY;
        if (!status)
            status = tree_set_mode(&tree, info.id, mode);
        ufree(path);
        if (status)
            result = error(argv[at], status);
    }
    return result;
}
