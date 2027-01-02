#include "command.h"

static bool identifier(const char *first, const char *last, uint32_t *value) {
    if (first == last || !*first)
        return true;
    uint64_t id = 0;
    for (const char *digit = first; digit != last && *digit; ++digit) {
        if (*digit < '0' || *digit > '9')
            return false;
        id = id * 10 + (uint64_t)(*digit - '0');
        if (id >= AETHER_ID_UNCHANGED)
            return false;
    }
    *value = (uint32_t)id;
    return true;
}

int command(int argc, const char *const *argv) {
    bool follow = argc < 2 || !uequal(argv[1], "-h");
    int at = follow ? 1 : 2;
    if (argc <= at + 1)
        return error("usage: chown [-h] UID[:GID] FILE...", AETHER_INVALID);
    const char *ids = argv[at++];
    const char *separator = ids;
    while (*separator && *separator != ':')
        ++separator;
    struct aether_identity owner = {AETHER_ID_UNCHANGED, AETHER_ID_UNCHANGED};
    if (!identifier(ids, separator, &owner.uid) ||
        (*separator && !identifier(separator + 1, NULL, &owner.gid)) ||
        (owner.uid == AETHER_ID_UNCHANGED && owner.gid == AETHER_ID_UNCHANGED))
        return error(ids, AETHER_INVALID);
    int status = root();
    if (status)
        return error("fs/root", status);
    int result = 0;
    for (; at < argc; ++at) {
        char *path = absolute(argv[at]);
        struct tree_info info;
        status =
            path ? tree_lookup(&tree, path, follow, &info) : AETHER_NO_MEMORY;
        if (!status)
            status = tree_set_owner(&tree, info.id, owner);
        ufree(path);
        if (status)
            result = error(argv[at], status);
    }
    return result;
}
