#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/syscall.h>
#include <string.h>
#include <sys/auxv.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "--unprivileged")) {
        if (setuid(65534) != 0)
            return 1;
        execvp(argv[2], &argv[2]);
        return 1;
    }
    const struct aether_bootstrap *boot =
        (const void *)(uintptr_t)getauxval(AETHER_AT_BOOTSTRAP);
    if (!boot || argc != 2 || strcmp(argv[1], "--remove"))
        return 1;
    int64_t channel =
        ambus_resolve(boot->endpoint, "test/wifi-remove", UINT64_C(1000000000));
    if (channel < 0)
        return 1;
    struct aether_message message = {0};
    return aether_channel_send(channel, &message) != AETHER_OK;
}
