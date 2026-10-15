#include <aether/boot.h>

/* The bootstrap, kept for whoever asks later. */

const struct aether_bootstrap *aether_entry_bootstrap_value;

const struct aether_bootstrap *aether_entry_bootstrap(void) {
    return aether_entry_bootstrap_value;
}
