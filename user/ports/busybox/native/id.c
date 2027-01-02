#include "command.h"

int command(int argc, const char *const *argv) {
    struct aether_program_info info;
    int status = aether_program_info(AETHER_CURRENT_THREAD, &info);
    if (status)
        return error("credentials", status);
    if (argc == 1)
        return print("uid=%u gid=%u\n", info.identity.uid, info.identity.gid);
    if (argc == 2 && uequal(argv[1], "-u"))
        return print("%u\n", info.identity.uid);
    if (argc == 2 && uequal(argv[1], "-g"))
        return print("%u\n", info.identity.gid);
    return error("usage: id [-u|-g]", AETHER_INVALID);
}
