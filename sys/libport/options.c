#include "port.h"
#include <getopt.h>
#include <stdio.h>
#include <sys/utsname.h>

int optind = 1, opterr = 1, optopt, optreset;
char *optarg;

int getopt(int argc, char *const *argv, const char *options) {
    static const char *next;
    if (optreset || !optind) {
        next = NULL;
        optind = 1;
        optreset = 0;
    }
    optarg = NULL;
    if (!next || !*next) {
        if (optind >= argc || !argv[optind] || argv[optind][0] != '-' ||
            !argv[optind][1])
            return -1;
        if (!strcmp(argv[optind], "--")) {
            ++optind;
            return -1;
        }
        next = argv[optind++] + 1;
    }
    optopt = (unsigned char)*next++;
    const char *spec = strchr(options, optopt);
    if (!spec || optopt == ':') {
        if (opterr && *options != ':')
            fprintf(stderr, "%s: unknown option -%c\n", argv[0], optopt);
        return '?';
    }
    if (spec[1] == ':') {
        if (*next)
            optarg = (char *)next;
        else if (spec[2] != ':') {
            if (optind >= argc) {
                if (opterr && *options != ':')
                    fprintf(stderr, "%s: -%c requires an argument\n", argv[0],
                            optopt);
                return *options == ':' ? ':' : '?';
            }
            optarg = argv[optind++];
        }
        next = NULL;
    }
    return optopt;
}

int uname(struct utsname *value) {
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return port_error(EIO);
    *value = (struct utsname){.sysname = "Aether",
                              .nodename = AETHER_HOSTNAME,
#if defined(__x86_64__)
                              .machine = "x86_64"
#elif defined(__aarch64__)
                              .machine = "aarch64"
#elif __riscv_xlen == 64
                              .machine = "riscv64"
#else
                              .machine = "riscv32"
#endif
    };
    snprintf(value->release, sizeof(value->release), "%u", info.abi_version);
    snprintf(value->version, sizeof(value->version), "ABI %u",
             info.abi_version);
    return 0;
}
