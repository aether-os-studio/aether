#include <aether/boot.h>

extern int port_main(int argc, char **argv, char **envp);
extern int port_start(const struct aether_bootstrap *boot,
                      int (*entry)(int, char **, char **));

int aether_main(const struct aether_bootstrap *boot) {
    return port_start(boot, port_main);
}
