#include "port.h"
#include <getopt.h>
#include <stdio.h>
#include <sys/utsname.h>

int optind = 1, opterr = 1, optopt, optreset;
char *optarg;

int getopt(int argc, char *const *argv, const char *options) {
    return getopt_long(argc, argv, options, NULL, NULL);
}

int getopt_long(int argc, char *const *argv, const char *options,
                const struct option *longs, int *index) {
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
        if (longs && argv[optind][1] == '-') {
            char *name = argv[optind++] + 2;
            size_t length = strcspn(name, "=");
            int match = -1;
            optopt = 0;
            for (int i = 0; longs[i].name; ++i) {
                if (strncmp(name, longs[i].name, length))
                    continue;
                if (!longs[i].name[length]) {
                    match = i;
                    break;
                }
                match = match == -1 ? i : -2;
            }
            if (match < 0 || !length)
                return '?';
            const struct option *entry = &longs[match];
            if (name[length]) {
                if (entry->has_arg == no_argument)
                    return '?';
                optarg = name + length + 1;
            } else if (entry->has_arg == required_argument) {
                if (optind >= argc)
                    return *options == ':' ? ':' : '?';
                optarg = argv[optind++];
            }
            if (index)
                *index = match;
            if (entry->flag) {
                *entry->flag = entry->val;
                return 0;
            }
            return entry->val;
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
