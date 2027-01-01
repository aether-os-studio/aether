#include <aether/boot.h>
#include <aether/exec.h>

/* The bootstrap, kept for whoever asks later. */

const struct aether_bootstrap *aether_entry_bootstrap_value;

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    return aether_entry_bootstrap_value;
}

const char *aether_executable_path(void) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot)
        return NULL;
    const uintptr_t *entry = (const void *)(uintptr_t)boot->auxv;
    for (; entry && entry[0]; entry += 2) {
        if (entry[0] == AETHER_AT_EXEC_PATH)
            return (const char *)entry[1];
    }
    return NULL;
}
