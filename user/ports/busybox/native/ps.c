#include "command.h"

int command(int argc, const char *const *argv) {
    if (argc > 2 || (argc == 2 && !uequal(argv[1], "-A")))
        return error("usage: ps [-A]", AETHER_INVALID);
    int status = print("PID\tPPID\tTHREADS\tSTATE\tCPU(ms)\n");
    uint64_t cursor = 0;
    struct aether_program_sample row;
    while (!status && !(status = aether_program_next(cursor, &row))) {
        cursor = row.info.identifier;
        status =
            print("%llu\t%llu\t%llu\t%u\t%llu\n", (unsigned long long)cursor,
                  (unsigned long long)row.parent,
                  (unsigned long long)row.info.members, row.info.state,
                  (unsigned long long)(row.runtime_ns / 1000000));
    }
    return status == AETHER_NOT_FOUND ? AETHER_OK : status;
}
