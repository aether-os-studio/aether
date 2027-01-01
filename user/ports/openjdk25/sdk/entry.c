#include <aether/boot.h>
#include <stdlib.h>

extern void aether_c_init(const struct aether_bootstrap *boot);
extern int main(int argc, char **argv);

int aether_main(const struct aether_bootstrap *boot) {
    aether_c_init(boot);
    exit(main((int)boot->argument_count, (char **)(uintptr_t)boot->argv));
}
