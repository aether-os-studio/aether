#include "command.h"

int command(int argc, const char *const *argv) {
    uint32_t action = AETHER_PROGRAM_TERMINATE;
    int signal = 15;
    int arg = 1;
    if (arg < argc && argv[arg][0] == '-') {
        const char *option = argv[arg++] + 1;
        if (uequal(option, "KILL") || uequal(option, "9"))
            signal = 9;
        else if (uequal(option, "TERM") || uequal(option, "15"))
            signal = 15;
        else if (uequal(option, "INT") || uequal(option, "2"))
            signal = 2;
        else if (uequal(option, "STOP") || uequal(option, "19"))
            action = AETHER_PROGRAM_PAUSE;
        else if (uequal(option, "CONT") || uequal(option, "18"))
            action = AETHER_PROGRAM_RESUME;
        else if (uequal(option, "0"))
            action = AETHER_PROGRAM_CHECK;
        else
            return error(option, AETHER_INVALID);
    }
    if (arg == argc)
        return error("usage: kill [-TERM|-KILL|-INT|-STOP|-CONT|-0] PID...",
                     AETHER_INVALID);
    int result = 0;
    for (; arg < argc; ++arg) {
        uint64_t pid;
        int status = number(argv[arg], &pid) && pid
                         ? aether_program_control(pid, action, 128 + signal)
                         : AETHER_INVALID;
        if (status)
            result = error(argv[arg], status);
    }
    return result;
}
